/*
 * as_ll_optik — the OPTIK sorted linked-list set (ASCYLIB linkedlist-optik),
 * on NHARTS harts.
 *
 * Every node carries an OPTIK lock (sw/include/as_optik.h). A search takes
 * no lock and remembers the version of the last node it passed; an update
 * then locks that node only if its version is still the one it saw — one
 * CAS validates and locks, with no second pass. A delete also locks the
 * victim, which stays locked (odd) for good: anyone later standing on it
 * fails to lock it and restarts.
 *
 * Port: ASCYLIB's linkedlist-optik.c (optik_find, _insert, _delete) as it
 * is, OPTIK_INTEGER; each version's load ordered before the next pointer's
 * (OPTIK_READ), which x86 gives for free; nodes from a bump pool, never
 * reused (ASCYLIB's ssmem frees them).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; the list sorted and unlocked at rest.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"
#include "as_optik.h"

typedef volatile struct node_l {
    int64_t key;
    int64_t val;
    volatile struct node_l *next;
    optik_t lock;
    uint8_t padding[64 - 32];
} node_l_t;

DEFINE_POOL(nodes, node_l_t, AS_POOL_NODES);
static struct { node_l_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));

static node_l_t *new_node_l(int64_t key, int64_t val, node_l_t *next)
{
    node_l_t *n = (node_l_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next; optik_init(&n->lock);
    return n;
}

static int64_t optik_find(int64_t key)
{
    node_l_t *curr = set.head;
    while (curr->key < key) curr = curr->next;
    return curr->key == key ? curr->val : 0;
}

static int optik_insert(int64_t key, int64_t val)
{
    optik_t pred_ver = OPTIK_INIT;
    node_l_t *newnode = NULL;
restart:;
    node_l_t *curr = set.head, *pred;
    do {
        optik_t curr_ver = OPTIK_READ(curr->lock);
        pred = curr;
        pred_ver = curr_ver;
        curr = curr->next;
    } while (curr->key < key);
    if (curr->key == key) return 0;
    // ASCYLIB allocates a node a try and frees it on a failed lock; with no
    // free here, one node a call.
    if (!newnode) newnode = new_node_l(key, val, curr);
    else newnode->next = curr;
    if (!optik_trylock_version(&pred->lock, pred_ver)) goto restart;
    pred->next = newnode;          // the CAS above (a full barrier) published newnode's fields
    optik_unlock(&pred->lock);
    return 1;
}

static int64_t optik_delete(int64_t key)
{
    optik_t pred_ver = OPTIK_INIT, curr_ver = OPTIK_INIT;
restart:;
    node_l_t *curr = set.head, *pred;
    curr_ver = OPTIK_READ(curr->lock);
    do {
        pred = curr;
        pred_ver = curr_ver;
        curr = curr->next;
        curr_ver = OPTIK_READ(curr->lock);
    } while (curr->key < key);
    if (curr->key != key) return 0;
    node_l_t *cnxt = curr->next;
    if (!optik_trylock_version(&pred->lock, pred_ver)) goto restart;
    if (!optik_trylock_version(&curr->lock, curr_ver)) {
        optik_revert(&pred->lock);
        goto restart;
    }
    pred->next = cnxt;
    optik_unlock(&pred->lock);
    return curr->val;
}

static void set_init(void)
{
    node_l_t *max = new_node_l(INT64_MAX, 0, NULL);
    set.head = new_node_l(INT64_MIN, 0, max);
}
// Values are k + 1: ASCYLIB returns the value, 0 meaning "not there".
static int  set_insert(int64_t k) { return optik_insert(k, k + 1); }
static int  set_delete(int64_t k) { return optik_delete(k) != 0; }
static int  set_find(int64_t k)   { return optik_find(k) != 0; }

static long set_size(void)
{
    long size = 0;
    for (node_l_t *n = set.head->next; n->next != NULL; n = n->next) size++;
    return size;
}

// At rest: keys strictly increasing, every linked node unlocked.
static int set_sane(void)
{
    int64_t last = INT64_MIN;
    for (node_l_t *n = set.head; n != NULL; n = n->next) {
        if (optik_is_locked(n->lock)) return 0;
        if (n != set.head && n->key <= last) return 0;
        last = n->key;
    }
    return 1;
}

int main(void) { as_run(); }
