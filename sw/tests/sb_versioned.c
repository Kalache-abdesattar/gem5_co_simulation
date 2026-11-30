/*
 * sb_versioned — Gramoli, Kuznetsov, Ravi and Shang's versioned list, VBL
 * (Synchrobench linkedlists/versioned), on NHARTS harts.
 *
 * A sorted list with a versioned try-lock in every node: a 32-bit word,
 * odd while locked, bumped by two by every locked update. An update
 * traverses with no lock, validates its window (re-reading versions and
 * deleted flags, restarting only the part that changed), then locks the
 * predecessor at the version it validated — a CAS that fails if anything
 * changed since — and links or unlinks. A delete also locks the victim and
 * flags it deleted. A lookup takes no lock and validates nothing:
 * "concurrency-optimal", it rejects no schedule it need not.
 *
 * Port: Synchrobench's versioned-linkedlist.c (set_contains, validate,
 * traverse, set_insert, set_remove), utils/versioned-lock (get_version,
 * try_lock_at_version, spinlock, unlock_and_increment_version) and mixin.c
 * (the sentinels, set_size) as they are, with C11 atomics (<stdatomic.h>,
 * sequentially consistent, as written; gcc maps them to lr.aqrl/sc.rl,
 * amoadd.aqrl and fenced loads); nodes from a bump pool, never reused,
 * unpadded and packed as calloc packs them, so neighbours share lines.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the list sorted, every node in
 * it neither deleted nor locked.
 *
 * Reference: V. Gramoli, P. Kuznetsov, S. Ravi and D. Shang, "A
 * concurrency-optimal list-based set", DISC 2015 (arXiv:1502.01633);
 * V. Gramoli, "More than you ever wanted to know about synchronization:
 * Synchrobench", PPoPP 2015.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include "as_set.h"

typedef int64_t val_t;
typedef uint32_t verlock_t;

typedef struct node {
    val_t val;
    struct node *next;
    int deleted;
    _Atomic(verlock_t) lock;
} node_t;                    /* 24 bytes, unpadded as Synchrobench's: nodes share lines */

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
static struct { node_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));

// ── utils/versioned-lock ──────────────────────────────────────────────────
static verlock_t get_version(_Atomic(verlock_t) *lock) { return atomic_load(lock) & ~((verlock_t)1); }
static int try_lock_at_version(_Atomic(verlock_t) *lock, verlock_t version)
{
    return atomic_compare_exchange_strong(lock, &version, version + 1);
}
static void spinlock(_Atomic(verlock_t) *lock) { while (!try_lock_at_version(lock, get_version(lock))) {} }
static void unlock_and_increment_version(_Atomic(verlock_t) *lock) { atomic_fetch_add(lock, 1); }

// ── mixin.c ───────────────────────────────────────────────────────────────
static node_t *new_node(val_t val, node_t *next)
{
    node_t *node = (node_t *)pool_alloc(&nodes);     /* calloc in Synchrobench */
    if (!node) cosim_fail(__LINE__);
    node->val = val; node->next = next; node->deleted = 0;
    atomic_init(&node->lock, 0);
    return node;
}

// ── versioned-linkedlist.c ────────────────────────────────────────────────
static int vbl_contains(val_t val)
{
    node_t *curr = set.head;
    while (curr->val < val) curr = curr->next;
    return curr->val == val && !curr->deleted;
}

static int validate(val_t val, node_t **prev, node_t **curr, verlock_t *prev_version)
{
partial_abort:
    *prev_version = get_version(&(*prev)->lock);
    if ((*prev)->deleted) return false;                      /* full abort */
    *curr = (*prev)->next;
    while ((*curr)->val < val) {
        *prev_version = get_version(&(*curr)->lock);
        if ((*curr)->deleted) goto partial_abort;
        *prev = *curr;
        *curr = (*curr)->next;
    }
    return true;
}

static void traverse(val_t val, node_t **prev, node_t **curr, node_t *start)
{
    *prev = start;
    *curr = start;
    while ((*curr)->val < val) {
        *prev = *curr;
        *curr = (*curr)->next;
    }
}

static int vbl_insert(val_t val)
{
    node_t *prev = NULL, *curr = NULL, *new_ = NULL;
    verlock_t prev_version;
restart_from_traverse:
    traverse(val, &prev, &curr, set.head);
restart_from_validate:
    if (!validate(val, &prev, &curr, &prev_version)) goto restart_from_traverse;
    if (curr->deleted) goto restart_from_traverse;
    if (curr->val == val) return false;
    if (new_ == NULL) new_ = new_node(val, NULL);
    new_->next = curr;
    if (!try_lock_at_version(&prev->lock, prev_version)) goto restart_from_validate;
    prev->next = new_;
    unlock_and_increment_version(&prev->lock);
    return true;
}

static int vbl_remove(val_t val)
{
    node_t *prev = NULL, *curr = NULL;
    verlock_t prev_version;
restart_from_traverse:
    traverse(val, &prev, &curr, set.head);
restart_from_validate:
    if (!validate(val, &prev, &curr, &prev_version)) goto restart_from_traverse;
    if (curr->val != val || curr->deleted) return false;
    if (!try_lock_at_version(&prev->lock, prev_version)) goto restart_from_validate;
    spinlock(&curr->lock);
    curr->deleted = true;
    prev->next = curr->next;
    unlock_and_increment_version(&curr->lock);
    unlock_and_increment_version(&prev->lock);
    return true;
}

static void set_init(void)
{
    node_t *max = new_node(INT64_MAX, NULL);
    set.head = new_node(INT64_MIN, max);
}
static int set_insert(int64_t k) { return vbl_insert(k); }
static int set_delete(int64_t k) { return vbl_remove(k); }
static int set_find(int64_t k)   { return vbl_contains(k); }

static long set_size(void)
{
    long size = 0;
    for (node_t *curr = set.head->next; curr->next != NULL; curr = curr->next) size++;
    return size;
}

static int set_sane(void)
{
    val_t last = INT64_MIN;
    for (node_t *n = set.head; n != NULL; n = n->next) {
        if (n->deleted || (atomic_load(&n->lock) & 1)) return 0;
        if (n != set.head && n->val <= last) return 0;
        last = n->val;
    }
    return 1;
}

int main(void) { as_run(); }
