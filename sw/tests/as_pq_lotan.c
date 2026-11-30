/*
 * as_pq_lotan — Lotan and Shavit's lock-free priority queue (ASCYLIB
 * priorityqueue-lotanshavit_lf), on NHARTS harts.
 *
 * A lock-free skip list (as as_sl_herlihy_lf: marked next pointers, top
 * level first) ordered by priority. deleteMin walks the bottom level from
 * the head and tries to claim the first node not yet marked at its top
 * level by marking all its levels; the hart that marks level 0 wins it and
 * unlinks it with a search; the others go on to the next node. Every hart
 * contends for the same few nodes at the front.
 *
 * Port: ASCYLIB's lotanshavit_lf.c (fraser_search, _search_no_cleanup,
 * mark_node_ptrs, fraser_insert, prioritySL_deleteMin) and skiplist.c
 * (get_rand_level, the sentinels) as they are; ATOMIC_CAS_MB from LR/SC (a
 * full barrier); levelmax 5; nodes from a bump pool, never reused.
 *
 * Workload and check: every hart inserts AS_OPS keys of its own (k * NHARTS
 * + hart, so all distinct) and, at random between them, removes about as
 * many minima; then hart 0 drains the queue, which must now give its keys in
 * increasing order. Every key must come out exactly once.
 *
 * Reference: I. Lotan and N. Shavit, "Skiplist-based concurrent priority
 * queues", IPDPS 2000; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define SL_LEVELMAX 5

typedef volatile struct sl_node {
    int64_t key;
    int64_t val;
    uint32_t deleted;
    uint32_t toplevel;
    volatile struct sl_node *next[SL_LEVELMAX];
    uint8_t pad[64 - 24 - 8 * SL_LEVELMAX];
} __attribute__((aligned(64))) sl_node_t;

DEFINE_POOL(nodes, sl_node_t, NHARTS * AS_OPS + 8);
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
        if ((int)(bench_rand(&lvl_seed[hartid()][0]) % 101) < 50) level++;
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
    sl_node_t *left = set.head, *right = NULL;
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
    return cas;
}

static int64_t prioritySL_deleteMin(void)
{
    int64_t result = 0;
    sl_node_t *node = GET_UNMARKED(set.head->next[0]);
    while (node->next[0] != NULL) {
        if (!IS_MARKED(node->next[node->toplevel - 1])) {
            if (mark_node_ptrs(node)) {
                result = node->val;
                fraser_search(node->key, NULL, NULL);
                break;
            }
        }
        node = GET_UNMARKED(node->next[0]);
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

static uint8_t seen[NHARTS][AS_OPS];
static volatile int64_t bad;

static void got(int64_t v)        /* v = key + 1, key = i * NHARTS + p */
{
    int64_t k = v - 1;
    if (k < 0 || k >= (int64_t)NHARTS * AS_OPS) { bad = 1; return; }
    seen[k % NHARTS][k / NHARTS]++;
}

int main(void)
{
    int h = hartid();
    if (h == 0) {
        for (int j = 0; j < NHARTS; j++) lvl_seed[j][0] = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(j + 11);
        sl_node_t *max = sl_new_simple_node(INT64_MAX, 0, SL_LEVELMAX);
        sl_node_t *min = sl_new_simple_node(INT64_MIN, 0, SL_LEVELMAX);
        for (int i = 0; i < SL_LEVELMAX; i++) { max->next[i] = NULL; min->next[i] = max; }
        set.head = min;
    }
    bsync();
    uint64_t s = 0x2545f4914f6cdd1dULL * (uint64_t)(h + 5);
    int inserted = 0;
    while (inserted < AS_OPS) {
        if (bench_rand(&s) & 1) {
            int64_t k = (int64_t)inserted * NHARTS + h;
            if (!fraser_insert(k, k + 1)) bad = 1;           /* keys are distinct */
            inserted++;
        } else {
            int64_t v = prioritySL_deleteMin();
            if (v) got(v);
        }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = prioritySL_deleteMin(); if (v) got(v); }
    bsync();
    if (h != 0) BENCH_END(1);
    int64_t last = -1;
    for (int64_t v; (v = prioritySL_deleteMin()) != 0;) {
        if (v <= last) bad = 1;                              /* at rest: increasing */
        last = v;
        got(v);
    }
    int ok = !bad && GET_UNMARKED(set.head->next[0])->next[0] == NULL;
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
