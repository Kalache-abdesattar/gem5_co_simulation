/*
 * as_sl_herlihy — Herlihy, Lev, Luchangco and Shavit's optimistic (lazy)
 * skip list with a lock per node (ASCYLIB skiplist-herlihy_lb), on NHARTS
 * harts.
 *
 * A search takes no lock. An insert locks its predecessors bottom up,
 * checks that none is marked and each still points at its successor, links
 * the new node at every level and sets it fully linked; on a failed check it
 * unlocks, backs off and searches again. A delete locks the victim and marks
 * it (the logical delete), then locks and validates the predecessors the
 * same way and unlinks it at every level. A find takes no lock: the key is
 * there if its node is fully linked and unmarked.
 *
 * Port: ASCYLIB's herlihy.c (optimistic_search, _left_search, _find,
 * _insert, _delete, ok_to_delete, unlock_levels) and skiplist-lock.c
 * (get_rand_level, the sentinels) as they are, without the global lock (its
 * default); ASCYLIB's default TAS locks (a CAS loop, the CAS from LR/SC, a
 * full barrier) and a release fence on unlock; levelmax floor(log2(initial)), as its test
 * sets it; the new node's next pointers before it is linked (fence w,w),
 * which x86 gives for free; nodes from a bump pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest every level sorted, a node on
 * no level above its own and on the bottom one too, every node fully linked,
 * unmarked and unlocked.
 *
 * Reference: M. Herlihy, Y. Lev, V. Luchangco and N. Shavit, "A simple
 * optimistic skiplist algorithm", SIROCCO 2007; T. David et al., ASCYLIB,
 * ASPLOS 2015.
 */
#include "as_set.h"

#define SL_LEVELMAX 5        /* floor(log2(AS_KEYS / 2)) for the default AS_KEYS */
#define MAX_BACKOFF 131071

typedef volatile uint32_t ptlock_t;

typedef volatile struct sl_node {
    int64_t key;
    int64_t val;
    uint32_t toplevel;
    volatile uint32_t marked;
    volatile uint32_t fullylinked;
    volatile uint32_t padding;
    ptlock_t lock;
    uint32_t pad1;
    volatile struct sl_node *next[SL_LEVELMAX];
    uint8_t pad[128 - 40 - 8 * SL_LEVELMAX];
} __attribute__((aligned(64))) sl_node_t;

DEFINE_POOL(nodes, sl_node_t, AS_POOL_NODES);
static struct { sl_node_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));
static uint64_t lvl_seed[NHARTS][8] __attribute__((aligned(64)));
static const unsigned int levelmax = SL_LEVELMAX;

// ASCYLIB's default lock (lock_if.h, TAS): spin on the CAS itself, pausing
// between tries; trylock one CAS. Spinning on plain loads instead (test-and-
// test-and-set) can starve a waiter against a hart that drops and retakes
// the lock in a retry loop (as_drachsler did, on eight out-of-order harts).
static inline void TAS_PAUSE(void) { for (int i = 0; i < 16; i++) __asm__ volatile("nop"); }
static inline void LOCK(ptlock_t *l)
{
    while (conc_cas32(l, 0, 1) == 1) TAS_PAUSE();
}
static inline int TRYLOCK(ptlock_t *l)
{
    return conc_cas32(l, 0, 1) == 0;
}
static inline void UNLOCK(ptlock_t *l)
{
    __asm__ volatile("fence rw,w" ::: "memory");
    *l = 0;
}
static inline void nop_rep(unsigned int n) { for (unsigned int i = 0; i < n; i++) __asm__ volatile("nop"); }
#define PAUSE __asm__ volatile("nop")

static int get_rand_level(void)
{
    int level = 1;
    for (unsigned int i = 0; i < levelmax - 1; i++) {
        if ((int)(bench_rand(&lvl_seed[hartid()][0]) % 100) < 50) level++;
        else break;
    }
    return level;
}

static sl_node_t *sl_new_simple_node(int64_t key, int64_t val, int toplevel)
{
    sl_node_t *node = (sl_node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key; node->val = val; node->toplevel = (uint32_t)toplevel;
    node->marked = 0; node->fullylinked = 0; node->lock = 0;
    return node;
}

static int ok_to_delete(sl_node_t *node, int found)
{
    return node->fullylinked && ((int)node->toplevel - 1) == found && !node->marked;
}

static int optimistic_search(int64_t key, sl_node_t **preds, sl_node_t **succs)
{
restart:;
    int found = -1;
    sl_node_t *pred = set.head, *curr;
    for (int i = (int)pred->toplevel - 1; i >= 0; i--) {
        curr = pred->next[i];
        while (key > curr->key) {
            pred = curr;
            curr = pred->next[i];
        }
        if (preds != NULL) {
            preds[i] = pred;
            if (pred->marked) goto restart;
        }
        succs[i] = curr;
        if (found == -1 && key == curr->key) found = i;
    }
    return found;
}

static sl_node_t *optimistic_left_search(int64_t key)
{
    sl_node_t *pred = set.head, *curr, *nd = NULL;
    for (int i = (int)pred->toplevel - 1; i >= 0; i--) {
        curr = pred->next[i];
        while (key > curr->key) {
            pred = curr;
            curr = pred->next[i];
        }
        if (key == curr->key) { nd = curr; break; }
    }
    return nd;
}

static int64_t optimistic_find(int64_t key)
{
    sl_node_t *nd = optimistic_left_search(key);
    return (nd != NULL && !nd->marked && nd->fullylinked) ? nd->val : 0;
}

static void unlock_levels(sl_node_t **nodes_, int highestlevel)
{
    sl_node_t *old = NULL;
    for (int i = 0; i <= highestlevel; i++) {
        if (old != nodes_[i]) UNLOCK(&nodes_[i]->lock);
        old = nodes_[i];
    }
}

static int optimistic_insert(int64_t key, int64_t val)
{
    sl_node_t *succs[SL_LEVELMAX], *preds[SL_LEVELMAX];
    sl_node_t *node_found, *prev_pred, *new_node, *pred, *succ;
    int toplevel = get_rand_level(), highest_locked, i, valid, found;
    unsigned int backoff = 1;
    while (1) {
        found = optimistic_search(key, preds, succs);
        if (found != -1) {
            node_found = succs[found];
            if (!node_found->marked) {
                while (!node_found->fullylinked) PAUSE;
                return 0;
            }
            continue;
        }
        highest_locked = -1;
        prev_pred = NULL;
        valid = 1;
        for (i = 0; valid && i < toplevel; i++) {
            pred = preds[i];
            succ = succs[i];
            if (pred != prev_pred) {
                LOCK(&pred->lock);
                highest_locked = i;
                prev_pred = pred;
            }
            valid = !pred->marked && !succ->marked && pred->next[i] == succ;
        }
        if (!valid) {
            unlock_levels(preds, highest_locked);
            if (backoff > 5000) nop_rep(backoff & MAX_BACKOFF);
            backoff <<= 1;
            continue;
        }
        new_node = sl_new_simple_node(key, val, toplevel);
        for (i = 0; i < toplevel; i++) new_node->next[i] = succs[i];
        __asm__ volatile("fence w,w" ::: "memory");        /* its fields before it is linked */
        for (i = 0; i < toplevel; i++) preds[i]->next[i] = new_node;
        new_node->fullylinked = 1;
        unlock_levels(preds, highest_locked);
        return 1;
    }
}

static int64_t optimistic_delete(int64_t key)
{
    sl_node_t *succs[SL_LEVELMAX], *preds[SL_LEVELMAX];
    sl_node_t *node_todel = NULL, *prev_pred, *pred, *succ;
    int is_marked = 0, toplevel = -1, highest_locked, i, valid, found;
    unsigned int backoff = 1;
    while (1) {
        found = optimistic_search(key, preds, succs);
        if (is_marked || (found != -1 && ok_to_delete(succs[found], found))) {
            if (!is_marked) {
                node_todel = succs[found];
                LOCK(&node_todel->lock);
                toplevel = (int)node_todel->toplevel;
                if (node_todel->marked) {
                    UNLOCK(&node_todel->lock);
                    return 0;
                }
                node_todel->marked = 1;
                is_marked = 1;
            }
            highest_locked = -1;
            prev_pred = NULL;
            valid = 1;
            for (i = 0; valid && i < toplevel; i++) {
                pred = preds[i];
                succ = succs[i];
                if (pred != prev_pred) {
                    LOCK(&pred->lock);
                    highest_locked = i;
                    prev_pred = pred;
                }
                valid = !pred->marked && pred->next[i] == succ;
            }
            if (!valid) {
                unlock_levels(preds, highest_locked);
                if (backoff > 5000) nop_rep(backoff & MAX_BACKOFF);
                backoff <<= 1;
                continue;
            }
            for (i = toplevel - 1; i >= 0; i--) preds[i]->next[i] = node_todel->next[i];
            int64_t v = node_todel->val;
            UNLOCK(&node_todel->lock);
            unlock_levels(preds, highest_locked);
            return v;
        } else {
            return 0;
        }
    }
}

static void set_init(void)
{
    for (int h = 0; h < NHARTS; h++) lvl_seed[h][0] = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(h + 11);
    sl_node_t *max = sl_new_simple_node(INT64_MAX, 0, SL_LEVELMAX);
    sl_node_t *min = sl_new_simple_node(INT64_MIN, 0, SL_LEVELMAX);
    for (int i = 0; i < SL_LEVELMAX; i++) { max->next[i] = NULL; min->next[i] = max; }
    max->fullylinked = 1; min->fullylinked = 1;
    set.head = min;
}
static int set_insert(int64_t k) { return optimistic_insert(k, k + 1); }
static int set_delete(int64_t k) { return optimistic_delete(k) != 0; }
static int set_find(int64_t k)   { return optimistic_find(k) != 0; }

static long set_size(void)
{
    long size = 0;
    for (sl_node_t *n = set.head->next[0]; n->next[0] != NULL; n = n->next[0]) size++;
    return size;
}

static int set_sane(void)
{
    for (int i = 0; i < SL_LEVELMAX; i++) {
        int64_t last = INT64_MIN;
        for (sl_node_t *n = set.head->next[i]; n != NULL; n = n->next[i]) {
            if (n->key <= last || (int)n->toplevel <= i) return 0;
            if (n->lock || n->marked || !n->fullylinked) return 0;
            last = n->key;
            if (i > 0 && n->next[i] != NULL) {
                sl_node_t *m = set.head->next[0];
                while (m != n && m != NULL) m = m->next[0];
                if (m != n) return 0;
            }
        }
    }
    return !set.head->lock;
}

int main(void) { as_run(); }
