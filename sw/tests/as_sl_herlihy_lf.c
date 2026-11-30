/*
 * as_sl_herlihy_lf — the lock-free skip list of Herlihy and Shavit's book,
 * after Fraser (ASCYLIB skiplist-herlihy_lf), on NHARTS harts.
 *
 * Every level is a Harris list: a deleted node's next pointers are marked
 * (bit 0), top level first, and the hart that marks level 0 owns the
 * delete; it then searches again to unlink the node everywhere. An insert
 * searches without unlinking anything, links the node at level 0 by CAS —
 * which makes it present — then level by level up, searching again (and
 * cleaning up) whenever a level's CAS fails, and giving up the upper levels
 * if the node is meanwhile marked. A find takes no lock and skips marked
 * nodes. Nothing is locked anywhere.
 *
 * Port: ASCYLIB's herlihy.c (fraser_search, _search_no_cleanup(_succs),
 * _left_search, _find, mark_node_ptrs, fraser_remove, fraser_insert) and
 * skiplist.c (get_rand_level, the sentinels, sl_set_size) as they are;
 * ATOMIC_CAS_MB from LR/SC (a full barrier); levelmax floor(log2(initial)),
 * as its test sets it; nodes from a bump pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest every level sorted (strictly
 * over its unmarked nodes), an unmarked node on no level above its own and
 * on the bottom one too. (A marked node may stay linked on an upper level,
 * beside a new node of its key: an insert can link a level after the
 * delete's clean-up passed it, until a later search unlinks it.)
 *
 * Reference: M. Herlihy and N. Shavit, "The Art of Multiprocessor
 * Programming", 2008, ch. 14; K. Fraser, "Practical lock-freedom", PhD
 * thesis, 2004; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define SL_LEVELMAX 5        /* floor(log2(AS_KEYS / 2)) for the default AS_KEYS */

typedef volatile struct sl_node {
    int64_t key;
    int64_t val;
    uint32_t deleted;
    uint32_t toplevel;
    volatile struct sl_node *next[SL_LEVELMAX];
    uint8_t pad[64 - 24 - 8 * SL_LEVELMAX];
} __attribute__((aligned(64))) sl_node_t;

DEFINE_POOL(nodes, sl_node_t, AS_POOL_NODES);
static struct { sl_node_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));
static uint64_t lvl_seed[NHARTS][8] __attribute__((aligned(64)));
static const int levelmax = SL_LEVELMAX;

static inline int is_marked(uintptr_t i) { return (int)(i & (uintptr_t)0x01); }
static inline uintptr_t unset_mark(uintptr_t i) { return i & ~(uintptr_t)0x01; }
static inline uintptr_t set_mark(uintptr_t i) { return i | (uintptr_t)0x01; }
#define GET_UNMARKED(p) ((sl_node_t *)unset_mark((uintptr_t)(p)))
#define IS_MARKED(p) is_marked((uintptr_t)(p))
#define ATOMIC_CAS_MB(a, e, v) (conc_cas64((volatile uint64_t *)(a), (uint64_t)(e), (uint64_t)(v)) == (uint64_t)(e))

static int get_rand_level(void)
{
    int level = 1;
    for (int i = 0; i < levelmax - 1; i++) {
        if ((int)(bench_rand(&lvl_seed[hartid()][0]) % 101) < 50) level++;   /* rand_range(101) < 50 */
        else break;
    }
    return level;
}

static sl_node_t *sl_new_simple_node(int64_t key, int64_t val, int toplevel)
{
    sl_node_t *node = (sl_node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key; node->val = val; node->toplevel = (uint32_t)toplevel; node->deleted = 0;
    return node;
}

static int fraser_search(int64_t key, sl_node_t **left_list, sl_node_t **right_list)
{
    sl_node_t *left, *left_next, *right = NULL, *right_next;
retry:
    left = set.head;
    for (int i = levelmax - 1; i >= 0; i--) {
        left_next = left->next[i];
        if (is_marked((uintptr_t)left_next)) goto retry;
        for (right = left_next;; right = right_next) {
            right_next = right->next[i];
            while (is_marked((uintptr_t)right_next)) {
                right = (sl_node_t *)unset_mark((uintptr_t)right_next);
                right_next = right->next[i];
            }
            if (right->key >= key) break;
            left = right;
            left_next = right_next;
        }
        if (left_next != right && !ATOMIC_CAS_MB(&left->next[i], left_next, right)) goto retry;
        if (left_list != NULL) left_list[i] = left;
        if (right_list != NULL) right_list[i] = right;
    }
    return right->key == key;
}

static int fraser_search_no_cleanup(int64_t key, sl_node_t **left_list, sl_node_t **right_list)
{
    sl_node_t *left, *right = NULL;
    left = set.head;
    for (int i = levelmax - 1; i >= 0; i--) {
        right = GET_UNMARKED(left->next[i]);
        while (1) {
            if (!IS_MARKED(right->next[i])) {
                if (right->key >= key) break;
                left = right;
            }
            right = GET_UNMARKED(right->next[i]);
        }
        left_list[i] = left;
        right_list[i] = right;
    }
    return right->key == key;
}

static int fraser_search_no_cleanup_succs(int64_t key, sl_node_t **right_list)
{
    sl_node_t *left, *right = NULL;
    left = set.head;
    for (int i = levelmax - 1; i >= 0; i--) {
        right = GET_UNMARKED(left->next[i]);
        while (1) {
            if (!IS_MARKED(right->next[i])) {
                if (right->key >= key) break;
                left = right;
            }
            right = GET_UNMARKED(right->next[i]);
        }
        right_list[i] = right;
    }
    return right->key == key;
}

static sl_node_t *fraser_left_search(int64_t key)
{
    sl_node_t *left = NULL, *left_prev = set.head;
    for (int lvl = levelmax - 1; lvl >= 0; lvl--) {
        left = GET_UNMARKED(left_prev->next[lvl]);
        while (left->key < key || IS_MARKED(left->next[lvl])) {
            if (!IS_MARKED(left->next[lvl])) left_prev = left;
            left = GET_UNMARKED(left->next[lvl]);
        }
        if (left->key == key) break;
    }
    return left;
}

static int64_t fraser_find(int64_t key)
{
    sl_node_t *left = fraser_left_search(key);
    return left->key == key ? left->val : 0;
}

static int mark_node_ptrs(sl_node_t *n)
{
    int cas = 0;
    sl_node_t *n_next;
    for (int i = (int)n->toplevel - 1; i >= 0; i--) {
        do {
            n_next = n->next[i];
            if (is_marked((uintptr_t)n_next)) { cas = 0; break; }
            cas = ATOMIC_CAS_MB(&n->next[i], GET_UNMARKED(n_next), set_mark((uintptr_t)n_next));
        } while (!cas);
    }
    return cas;      /* if this hart marked level 0 */
}

static int64_t fraser_remove(int64_t key)
{
    sl_node_t *succs[SL_LEVELMAX];
    int64_t result = 0;
    if (!fraser_search_no_cleanup_succs(key, succs)) return 0;
    sl_node_t *node_del = succs[0];
    if (mark_node_ptrs(node_del)) {
        result = node_del->val;
        fraser_search(key, NULL, NULL);
    }
    return result;
}

static int fraser_insert(int64_t key, int64_t val)
{
    sl_node_t *new_, *pred, *succ;
    sl_node_t *succs[SL_LEVELMAX], *preds[SL_LEVELMAX];
    int i;
    new_ = NULL;
retry:
    if (fraser_search_no_cleanup(key, preds, succs)) return 0;
    /* ASCYLIB frees the node of a failed level-0 CAS and takes another; one
       node a call, never published until that CAS succeeds, is the same */
    if (new_ == NULL) new_ = sl_new_simple_node(key, val, get_rand_level());
    for (i = 0; i < (int)new_->toplevel; i++) new_->next[i] = succs[i];
    if (!ATOMIC_CAS_MB(&preds[0]->next[0], GET_UNMARKED(succs[0]), new_)) goto retry;
    for (i = 1; i < (int)new_->toplevel; i++) {
        while (1) {
            pred = preds[i];
            succ = succs[i];
            if (IS_MARKED(new_->next[i])) return 1;
            if (ATOMIC_CAS_MB(&pred->next[i], succ, new_)) break;
            fraser_search(key, preds, succs);
        }
    }
    return 1;
}

static void set_init(void)
{
    for (int h = 0; h < NHARTS; h++) lvl_seed[h][0] = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(h + 11);
    sl_node_t *max = sl_new_simple_node(INT64_MAX, 0, SL_LEVELMAX);
    sl_node_t *min = sl_new_simple_node(INT64_MIN, 0, SL_LEVELMAX);
    for (int i = 0; i < SL_LEVELMAX; i++) { max->next[i] = NULL; min->next[i] = max; }
    set.head = min;
}
static int set_insert(int64_t k) { return fraser_insert(k, k + 1); }
static int set_delete(int64_t k) { return fraser_remove(k) != 0; }
static int set_find(int64_t k)   { return fraser_find(k) != 0; }

static long set_size(void)
{
    long size = 0;
    sl_node_t *node = GET_UNMARKED(set.head->next[0]);
    while (node->next[0] != NULL) {
        if (!IS_MARKED(node->next[0])) size++;
        node = GET_UNMARKED(node->next[0]);
    }
    return size;
}

static int set_sane(void)
{
    for (int i = 0; i < SL_LEVELMAX; i++) {
        int64_t last = INT64_MIN, last_live = INT64_MIN;
        for (sl_node_t *n = GET_UNMARKED(set.head->next[i]); n != NULL; n = GET_UNMARKED(n->next[i])) {
            if (n->key < last || (int)n->toplevel <= i) return 0;
            last = n->key;
            if (IS_MARKED(n->next[i]) || n->next[i] == NULL) continue;
            if (n->key <= last_live) return 0;
            last_live = n->key;
            if (IS_MARKED(n->next[0])) return 0;       /* unmarked above, marked at the bottom */
            if (i > 0) {
                sl_node_t *m = GET_UNMARKED(set.head->next[0]);
                while (m != n && m != NULL) m = GET_UNMARKED(m->next[0]);
                if (m != n) return 0;
            }
        }
    }
    return 1;
}

int main(void) { as_run(); }
