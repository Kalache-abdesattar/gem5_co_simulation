/*
 * as_ht_optik — the OPTIK hash table (ASCYLIB hashtable-optik1), on NHARTS
 * harts.
 *
 * Every bucket is a sorted list with one OPTIK lock for the whole bucket
 * (sw/include/as_optik.h). An update reads the bucket's version, searches
 * it with no lock, then locks the bucket only if the version has not moved
 * — validation and locking in one CAS — and restarts if it has. A find
 * takes no lock and validates nothing.
 *
 * Port: ASCYLIB's hashtable-optik1 (ht_new, ht_contains/add/remove,
 * ht_size; lists/linkedlist-optik.c without LL_GLOBAL_LOCK) as it is,
 * OPTIK_INTEGER; the version's load ordered before the bucket's reads
 * (OPTIK_READ), which x86 gives for free; nodes from a bump pool, never
 * reused. AS_HT_BUCKETS (8, a power of two) buckets, so that each holds
 * several of the AS_KEYS keys and the harts meet on them (ASCYLIB's default
 * is a bucket a key).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; every bucket sorted, holding only its
 * own keys, and unlocked at rest.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"
#include "as_optik.h"

#ifndef AS_HT_BUCKETS
#define AS_HT_BUCKETS 8
#endif

typedef volatile struct node_l {
    int64_t key;
    int64_t val;
    volatile struct node_l *next;
    uint64_t padding;
} node_l_t;

typedef struct intset_l {
    node_l_t *volatile head;
    optik_t lock;
    uint8_t padding[64 - 16];
} __attribute__((aligned(64))) intset_l_t;

DEFINE_POOL(nodes, node_l_t, AS_POOL_NODES);
static intset_l_t buckets[AS_HT_BUCKETS];
static const uint64_t ht_hash = AS_HT_BUCKETS - 1;

static node_l_t *new_node_l(int64_t key, int64_t val, node_l_t *next)
{
    node_l_t *n = (node_l_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    return n;
}

static int64_t optik_find(intset_l_t *set, int64_t key)
{
    node_l_t *curr = set->head;
    while (curr != NULL && curr->key < key) curr = curr->next;
    return (curr != NULL && curr->key == key) ? curr->val : 0;
}

static int optik_insert(intset_l_t *set, int64_t key, int64_t val)
{
    node_l_t *newnode = NULL;
restart:;
    volatile node_l_t *curr, *pred = NULL;
    optik_t pred_ver = OPTIK_READ(set->lock);
    curr = set->head;
    while (curr != NULL && curr->key < key) {
        pred = curr;
        curr = curr->next;
    }
    if (curr != NULL && curr->key == key) return 0;
    if (!optik_trylock_version(&set->lock, pred_ver)) goto restart;
    // ASCYLIB allocates after the lock, each success: the same here.
    newnode = new_node_l(key, val, (node_l_t *)curr);
    __asm__ volatile("fence w,w" ::: "memory");     // newnode's fields before it is linked
    if (pred != NULL) pred->next = newnode;
    else set->head = newnode;
    optik_unlock(&set->lock);
    return 1;
}

static int64_t optik_delete(intset_l_t *set, int64_t key)
{
restart:;
    volatile node_l_t *pred = NULL, *curr;
    int64_t result = 0;
    optik_t pred_ver = OPTIK_READ(set->lock);
    curr = set->head;
    while (curr != NULL && curr->key < key) {
        pred = curr;
        curr = curr->next;
    }
    if (curr == NULL || curr->key != key) return 0;
    if (!optik_trylock_version(&set->lock, pred_ver)) goto restart;
    result = curr->val;
    if (pred != NULL) pred->next = curr->next;
    else set->head = curr->next;
    optik_unlock(&set->lock);
    return result;
}

static void set_init(void)
{
    for (int i = 0; i < AS_HT_BUCKETS; i++) { buckets[i].head = NULL; optik_init(&buckets[i].lock); }
}
static int set_insert(int64_t k) { return optik_insert(&buckets[k & ht_hash], k, k + 1); }
static int set_delete(int64_t k) { return optik_delete(&buckets[k & ht_hash], k) != 0; }
static int set_find(int64_t k)   { return optik_find(&buckets[k & ht_hash], k) != 0; }

static long set_size(void)
{
    long size = 0;
    for (int i = 0; i < AS_HT_BUCKETS; i++)
        for (node_l_t *n = buckets[i].head; n != NULL; n = n->next) size++;
    return size;
}

static int set_sane(void)
{
    for (int i = 0; i < AS_HT_BUCKETS; i++) {
        if (optik_is_locked(buckets[i].lock)) return 0;
        int64_t last = INT64_MIN;
        for (node_l_t *n = buckets[i].head; n != NULL; n = n->next) {
            if (n->key <= last || (uint64_t)(n->key & ht_hash) != (uint64_t)i) return 0;
            last = n->key;
        }
    }
    return 1;
}

int main(void) { as_run(); }
