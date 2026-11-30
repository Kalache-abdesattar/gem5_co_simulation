/*
 * as_sl_optik — the OPTIK skip list (ASCYLIB skiplist-optik), on NHARTS
 * harts.
 *
 * Herlihy et al.'s lazy skip list with an OPTIK lock per node
 * (sw/include/as_optik.h) in place of its lock and validation. A search
 * takes no lock and remembers, for every level, the predecessor and the
 * version it saw there; an insert locks each predecessor bottom up with
 * lock_version, which says whether the version moved — if it did, it checks
 * by hand that the predecessor still points at the successor, and else
 * unlocks and searches again, keeping the levels it has linked. A delete
 * locks the victim, marks it unlinking, locks its predecessors the same way,
 * and unlinks it at every level at once. A find takes no lock.
 *
 * Port: ASCYLIB's skiplist-optik.c (sl_optik_search, _left_search, _find,
 * _insert, _delete, unlock_levels_down) and skiplist-lock.c (get_rand_level,
 * the sentinels) as they are, OPTIK_INTEGER; levelmax floor(log2(initial)),
 * as ASCYLIB's test sets it; each version's load ordered before the
 * pointer's (OPTIK_READ), and a new node's next pointer before its
 * predecessor's (fence w,w), which x86 gives for free; nodes from a bump
 * pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest every level sorted, a node
 * on a level no higher than its own and on the bottom one too, every node
 * valid and unlocked.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016; M. Herlihy et al., "A simple optimistic skiplist
 * algorithm", SIROCCO 2007; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"
#include "as_optik.h"

#define SL_LEVELMAX 5        /* floor(log2(AS_KEYS / 2)) for the default AS_KEYS */

typedef enum { ND_LINKING, ND_LINKED, ND_UNLINKING } sl_node_state_t;

typedef volatile struct sl_node {
    int64_t key;
    int64_t val;
    uint32_t toplevel;
    volatile sl_node_state_t state;
    optik_t lock;
    volatile struct sl_node *next[SL_LEVELMAX];
    uint8_t pad[128 - 32 - 8 * SL_LEVELMAX];
} __attribute__((aligned(64))) sl_node_t;

DEFINE_POOL(nodes, sl_node_t, AS_POOL_NODES);
static struct { sl_node_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));
static uint64_t lvl_seed[NHARTS][8] __attribute__((aligned(64)));
static const unsigned int levelmax = SL_LEVELMAX;

static inline int node_is_linking(sl_node_t *n)   { return n->state == ND_LINKING; }
static inline int node_is_unlinking(sl_node_t *n) { return n->state == ND_UNLINKING; }
static inline void node_set_valid(sl_node_t *n)   { n->state = ND_LINKED; }
static inline void node_set_unlinking(sl_node_t *n) { n->state = ND_UNLINKING; }

static int get_rand_level(void)
{
    int level = 1;
    for (unsigned int i = 0; i < levelmax - 1; i++) {
        if ((int)(bench_rand(&lvl_seed[hartid()][0]) % 100) < 50) level++;   /* rand_range(100) - 1 < 50 */
        else break;
    }
    return level;
}

static sl_node_t *sl_new_simple_node(int64_t key, int64_t val, int toplevel)
{
    sl_node_t *node = (sl_node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key;
    node->val = val;
    node->toplevel = (uint32_t)toplevel;
    node->state = ND_LINKING;
    optik_init(&node->lock);
    return node;
}

static sl_node_t *sl_new_node(int64_t key, int64_t val, sl_node_t *next, int toplevel)
{
    sl_node_t *node = sl_new_simple_node(key, val, toplevel);
    for (int i = 0; i < toplevel; i++) node->next[i] = next;
    return node;
}

static sl_node_t *sl_optik_search(int64_t key, sl_node_t **preds, sl_node_t **succs, optik_t *predsv)
{
restart:;
    sl_node_t *node_found = NULL;
    sl_node_t *pred = set.head;
    optik_t predv = OPTIK_READ(set.head->lock);
    for (int i = (int)pred->toplevel - 1; i >= 0; i--) {
        sl_node_t *curr = pred->next[i];
        optik_t currv = OPTIK_READ(curr->lock);
        while (key > curr->key) {
            predv = currv;
            pred = curr;
            curr = pred->next[i];
            currv = OPTIK_READ(curr->lock);
        }
        if (node_is_unlinking(pred)) goto restart;
        preds[i] = pred;
        succs[i] = curr;
        predsv[i] = predv;
        if (key == curr->key) node_found = curr;
    }
    return node_found;
}

static sl_node_t *sl_optik_left_search(int64_t key)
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

static int64_t sl_optik_find(int64_t key)
{
    sl_node_t *nd = sl_optik_left_search(key);
    return nd != NULL ? nd->val : 0;
}

static inline void unlock_levels_down(sl_node_t **nodes_, int low, int high)
{
    sl_node_t *old = NULL;
    for (int i = high; i >= low; i--) {
        if (old != nodes_[i]) optik_unlock(&nodes_[i]->lock);
        old = nodes_[i];
    }
}

#define PAUSE_AND_RETRY() do { OPTIK_PAUSE(); goto restart; } while (0)

static int sl_optik_insert(int64_t key, int64_t val)
{
    sl_node_t *preds[SL_LEVELMAX], *succs[SL_LEVELMAX];
    optik_t predsv[SL_LEVELMAX];
    sl_node_t *node_new = NULL;
    int toplevel = get_rand_level();
    int inserted_upto = 0;
restart:;
    sl_node_t *node_found = sl_optik_search(key, preds, succs, predsv);
    if (node_found != NULL && !inserted_upto) return 0;   /* ASCYLIB frees node_new here */
    if (node_new == NULL) node_new = sl_new_simple_node(key, val, toplevel);
    sl_node_t *pred_prev = NULL;
    for (int i = inserted_upto; i < toplevel; i++) {
        sl_node_t *pred = preds[i];
        if (pred_prev != pred && !optik_lock_version(&pred->lock, predsv[i])) {
            sl_node_t *succ = succs[i];
            if (node_is_unlinking(pred) || node_is_unlinking(succ) || pred->next[i] != succ) {
                unlock_levels_down(preds, inserted_upto, i);
                inserted_upto = i;
                PAUSE_AND_RETRY();
            }
        }
        node_new->next[i] = pred->next[i];
        __asm__ volatile("fence w,w" ::: "memory");        /* its next before it is linked */
        pred->next[i] = node_new;
        pred_prev = pred;
    }
    node_set_valid(node_new);
    unlock_levels_down(preds, inserted_upto, toplevel - 1);
    return 1;
}

static int64_t sl_optik_delete(int64_t key)
{
    sl_node_t *preds[SL_LEVELMAX], *succs[SL_LEVELMAX];
    optik_t predsv[SL_LEVELMAX];
    int my_delete = 0;
restart:;
    sl_node_t *node_found = sl_optik_search(key, preds, succs, predsv);
    if (node_found == NULL) return 0;
    if (!my_delete) {
        if (node_is_unlinking(node_found)) return 0;
        else if (node_is_linking(node_found)) PAUSE_AND_RETRY();
        optik_lock(&node_found->lock);
        if (node_is_unlinking(node_found)) {
            optik_unlock(&node_found->lock);
            return 0;
        }
        node_set_unlinking(node_found);
    }
    my_delete = 1;
    const int toplevel = (int)node_found->toplevel;
    sl_node_t *pred_prev = NULL;
    for (int i = 0; i < toplevel; i++) {
        sl_node_t *pred = preds[i];
        if (pred_prev != pred && !optik_lock_version(&pred->lock, predsv[i])) {
            if (node_is_unlinking(pred) || pred->next[i] != succs[i]) {
                unlock_levels_down(preds, 0, i);
                PAUSE_AND_RETRY();
            }
        }
        pred_prev = pred;
    }
    for (int i = (int)node_found->toplevel - 1; i >= 0; i--) preds[i]->next[i] = node_found->next[i];
    optik_unlock(&node_found->lock);
    unlock_levels_down(preds, 0, toplevel - 1);
    return node_found->val;
}

static void set_init(void)
{
    for (int h = 0; h < NHARTS; h++) lvl_seed[h][0] = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(h + 11);
    sl_node_t *max = sl_new_node(INT64_MAX, 0, NULL, SL_LEVELMAX);
    sl_node_t *min = sl_new_node(INT64_MIN, 0, max, SL_LEVELMAX);
    max->state = ND_LINKED; min->state = ND_LINKED;
    set.head = min;
}
static int set_insert(int64_t k) { return sl_optik_insert(k, k + 1); }
static int set_delete(int64_t k) { return sl_optik_delete(k) != 0; }
static int set_find(int64_t k)   { return sl_optik_find(k) != 0; }

static long set_size(void)
{
    long size = 0;
    for (sl_node_t *n = set.head->next[0]; n->next[0] != NULL; n = n->next[0]) size++;
    return size;
}

// At rest: each level sorted; a node on level i has toplevel > i and is on
// level 0 too; every node valid and unlocked.
static int set_sane(void)
{
    for (int i = 0; i < SL_LEVELMAX; i++) {
        int64_t last = INT64_MIN;
        for (sl_node_t *n = set.head->next[i]; n != NULL; n = n->next[i]) {
            if (n->key <= last || (int)n->toplevel <= i) return 0;
            if (optik_is_locked(n->lock) || n->state != ND_LINKED) return 0;
            last = n->key;
            if (i > 0 && n->next[i] != NULL) {
                sl_node_t *m = set.head->next[0];
                while (m != n && m != NULL) m = m->next[0];
                if (m != n) return 0;
            }
        }
    }
    return !optik_is_locked(set.head->lock);
}

int main(void) { as_run(); }
