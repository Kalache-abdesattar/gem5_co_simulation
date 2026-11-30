/*
 * as_spray — Alistarh, Kopinsky, Li and Shavit's SprayList (ASCYLIB
 * priorityqueue-alistarh), a relaxed priority queue, on NHARTS harts.
 *
 * A Fraser lock-free skip list (marked next pointers, top level first)
 * ordered by priority. deleteMin does not contend for the minimum: it
 * sprays — starts at the head at height floor(log2 p), jumps a random 1 to
 * floor(log2 p) + 1 nodes along each level, drops a level, and claims the
 * node it lands on by a fetch-and-increment of its deleted word, then marks
 * its pointers for the next search to unlink. About one deleteMin in p
 * instead cleans: it claims the first unclaimed node past the dummies, the
 * true minimum. p * floor(log2 p) / 2 dummy nodes at the front keep sprays
 * off the first few keys.
 *
 * Port: ASCYLIB's alistarh.c (alistarh_init, fraser_search, mark_node_ptrs,
 * alistarh_deleteMin, fraser_insert) and skiplist.c (get_rand_level,
 * floor_log_2, the sentinels) as they are, with the padding its test sets;
 * ATOMIC_CAS_MB from LR/SC and ATOMIC_FETCH_AND_INC_FULL from amoadd.aqrl,
 * both full barriers; rand_range from a per-hart xorshift; levelmax 5;
 * 64-byte nodes from a bump pool, never reused. fraser_insert's check for a
 * stale node of the same key at an upper level is kept as it is (it compares
 * with the address of that node's next array, so its CAS fails and the
 * search runs again); with every key distinct it never runs.
 *
 * Workload and check: every hart inserts AS_OPS keys of its own (k * NHARTS
 * + hart, so all distinct) and, at random between them, removes about as
 * many with deleteMin; then hart 0 drains the queue. Every key must come out
 * exactly once — a relaxed queue gives them in no set order — and only the
 * dummies stay.
 *
 * Reference: D. Alistarh, J. Kopinsky, J. Li and N. Shavit, "The SprayList:
 * a scalable relaxed priority queue", PPoPP 2015; T. David et al., ASCYLIB,
 * ASPLOS 2015.
 */
#include "as_set.h"

#define SL_LEVELMAX 5
#define KEY_MIN INT64_MIN
#define KEY_MAX INT64_MAX
#define FRASER_MAX_MAX_LEVEL SL_LEVELMAX
#define ALISTARH_LEVELS_TO_DESCEND 1

typedef int64_t skey_t;
typedef int64_t sval_t;

typedef volatile struct sl_node {
    skey_t key;
    sval_t val;
    uint32_t deleted;
    uint32_t toplevel;
    volatile struct sl_node *next[SL_LEVELMAX];
} __attribute__((aligned(64))) sl_node_t;
_Static_assert(sizeof(sl_node_t) == 64, "64-byte nodes");

typedef struct { sl_node_t *head; uint8_t pad[56]; } sl_intset_t;

DEFINE_POOL(nodes, sl_node_t, NHARTS * AS_OPS + 32);
static sl_intset_t set_s __attribute__((aligned(64)));
static sl_intset_t *const set = &set_s;
static const unsigned int levelmax = SL_LEVELMAX;
static uint64_t seed[NHARTS][8] __attribute__((aligned(64)));

static unsigned int num_threads, starting_height, max_jump_length, cleaner_percentage;
static sl_node_t *last_dummy_entry;

static inline int is_marked(uintptr_t i) { return (int)(i & (uintptr_t)0x01); }
static inline uintptr_t unset_mark(uintptr_t i) { return i & ~(uintptr_t)0x01; }
static inline uintptr_t set_mark(uintptr_t i) { return i | (uintptr_t)0x01; }
#define GET_UNMARKED(p) ((sl_node_t *)unset_mark((uintptr_t)(p)))
#define IS_MARKED(p) is_marked((uintptr_t)(p))
#define ATOMIC_CAS_MB(a, e, v) (conc_cas64((volatile uint64_t *)(a), (uint64_t)(e), (uint64_t)(v)) == (uint64_t)(e))

static inline uint32_t ATOMIC_FETCH_AND_INC_FULL(volatile uint32_t *p)
{
    uint32_t old;
    __asm__ volatile("amoadd.w.aqrl %0, %2, (%1)" : "=r"(old) : "r"(p), "r"(1) : "memory");
    return old;
}

static long rand_range(long r) { return (long)(bench_rand(&seed[hartid()][0]) % (uint64_t)r) + 1; }  /* 1..r */

static int get_rand_level(void)
{
    int level = 1;
    for (unsigned int i = 0; i < levelmax - 1; i++) {
        if (rand_range(101) < 50) level++;
        else break;
    }
    return level;
}

static int floor_log_2(unsigned int n)
{
    int pos = 0;
    if (n >= 1 << 16) { n >>= 16; pos += 16; }
    if (n >= 1 << 8)  { n >>= 8;  pos += 8; }
    if (n >= 1 << 4)  { n >>= 4;  pos += 4; }
    if (n >= 1 << 2)  { n >>= 2;  pos += 2; }
    if (n >= 1 << 1)  {           pos += 1; }
    return (n == 0) ? -1 : pos;
}

static sl_node_t *sl_new_simple_node(skey_t key, sval_t val, int toplevel)
{
    sl_node_t *node = (sl_node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key; node->val = val; node->toplevel = (uint32_t)toplevel; node->deleted = 0;
    return node;
}

static sl_node_t *sl_new_node(skey_t key, sval_t val, sl_node_t *next, int toplevel)
{
    sl_node_t *node = sl_new_simple_node(key, val, toplevel);
    for (unsigned int i = 0; i < levelmax; i++) node->next[i] = next;
    __asm__ volatile("fence rw,rw" ::: "memory");     /* MEM_BARRIER */
    return node;
}

static void fraser_search(skey_t key, sl_node_t **left_list, sl_node_t **right_list)
{
    sl_node_t *left, *left_next, *right = NULL, *right_next;
retry:
    left = set->head;
    for (int i = (int)levelmax - 1; i >= 0; i--) {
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
}

static void mark_node_ptrs(sl_node_t *n)
{
    sl_node_t *n_next;
    for (int i = (int)n->toplevel - 1; i >= 0; i--) {
        do {
            n_next = n->next[i];
            if (is_marked((uintptr_t)n_next)) break;
        } while (!ATOMIC_CAS_MB(&n->next[i], n_next, set_mark((uintptr_t)n_next)));
    }
}

static int fraser_insert(skey_t key, sval_t val)
{
    sl_node_t *new_, *new_next, *pred, *succ;
    sl_node_t *succs[FRASER_MAX_MAX_LEVEL], *preds[FRASER_MAX_MAX_LEVEL];
    int i;
    new_ = sl_new_simple_node(key, val, get_rand_level());
retry:
    fraser_search(key, preds, succs);
    if (succs[0]->key == key) {
        if (succs[0]->deleted) {
            mark_node_ptrs(succs[0]);
            goto retry;
        }
        return 0;                                   /* ASCYLIB frees new_ */
    }
    for (i = 0; i < (int)new_->toplevel; i++) new_->next[i] = succs[i];
    if (!ATOMIC_CAS_MB(&preds[0]->next[0], succs[0], new_)) goto retry;
    for (i = 1; i < (int)new_->toplevel; i++) {
        while (1) {
            pred = preds[i];
            succ = succs[i];
            new_next = new_->next[i];
            if (is_marked((uintptr_t)new_next)) return 1;
            if (new_next != succ && !ATOMIC_CAS_MB(&new_->next[i], unset_mark((uintptr_t)new_next), succ))
                break;
            if (succ->key == key) succ = (sl_node_t *)unset_mark((uintptr_t)succ->next);
            if (ATOMIC_CAS_MB(&pred->next[i], succ, new_)) break;
            fraser_search(key, preds, succs);
        }
    }
    return 1;
}

static void alistarh_init(int _num_threads, int padding)
{
    num_threads = (unsigned int)_num_threads;
    starting_height = (unsigned int)floor_log_2(num_threads);
    max_jump_length = (unsigned int)floor_log_2(num_threads) + 1;
    cleaner_percentage = (99 + (num_threads / 2)) / num_threads;
    cleaner_percentage = cleaner_percentage > 1 ? cleaner_percentage : 1;
    if (padding) {
        int num_dummies = (int)(num_threads * (unsigned int)floor_log_2(num_threads) / 2);
        for (int i = 1; i <= num_dummies; i++) fraser_insert(KEY_MIN + i, KEY_MIN + 1);
        last_dummy_entry = set->head;
        while (last_dummy_entry->next[0]->val == KEY_MIN + 1) last_dummy_entry = last_dummy_entry->next[0];
    } else {
        last_dummy_entry = set->head;
    }
}

static sval_t alistarh_deleteMin(void)
{
    sval_t result;
    sl_node_t *next, *node;
    int i, level;
retry:
    if (rand_range(100) <= (long)cleaner_percentage) {            /* become cleaner */
        result = 0;
        node = GET_UNMARKED(last_dummy_entry->next[0]);
        while (node->next[0] != NULL) {
            if (!node->deleted) {
                if (ATOMIC_FETCH_AND_INC_FULL(&node->deleted) == 0) {
                    mark_node_ptrs(node);
                    result = node->val;
                    fraser_search(node->key, NULL, NULL);
                    break;
                }
            }
            node = GET_UNMARKED(node->next[0]);
        }
        return result;
    } else {                                                       /* spray and mark as deleted */
        result = 0;
        node = set->head;
        next = NULL;
        for (level = (int)starting_height; level >= 0; level -= ALISTARH_LEVELS_TO_DESCEND) {
            i = (int)rand_range(max_jump_length);
            for (; i > 0; i--) {
                next = GET_UNMARKED(node->next[level]);
                if (next == NULL || next->next[0] == NULL) break;
                node = next;
            }
        }
        if (node == set->head) goto retry;
        if (node->val == KEY_MIN + 1) goto retry;
        if (node->deleted) goto retry;
        if (ATOMIC_FETCH_AND_INC_FULL(&node->deleted) == 0) {
            mark_node_ptrs(node);
            result = node->val;
        } else {
            goto retry;
        }
        return result;
    }
}

static int sl_set_size(void)
{
    int size = 0;
    sl_node_t *node = GET_UNMARKED(set->head->next[0]);
    while (node->next[0] != NULL) {
        if (!IS_MARKED(node->next[0])) size++;
        node = GET_UNMARKED(node->next[0]);
    }
    return size;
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
    seed[h][0] = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(h + 11);
    if (h == 0) {
        sl_node_t *max = sl_new_node(KEY_MAX, 0, NULL, SL_LEVELMAX);
        sl_node_t *min = sl_new_node(KEY_MIN, 0, max, SL_LEVELMAX);
        set->head = min;
        alistarh_init(NHARTS, 1);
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
            int64_t v = alistarh_deleteMin();
            if (v) got(v);
        }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = alistarh_deleteMin(); if (v) got(v); }
    bsync();
    if (h != 0) BENCH_END(1);
    for (int64_t v; (v = alistarh_deleteMin()) != 0;) got(v);
    int dummies = (int)(num_threads * (unsigned int)floor_log_2(num_threads) / 2);
    int ok = !bad && sl_set_size() == dummies;
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
