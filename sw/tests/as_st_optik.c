/*
 * as_st_optik — the OPTIK stack (ASCYLIB stack-optik), on NHARTS harts.
 *
 * One top pointer and one OPTIK lock in a line (sw/include/as_optik.h).
 * Push and pop read the version and the top, then lock only if the version
 * has not moved — one CAS validates and locks — and write the top under the
 * lock. Every hart works on the one line.
 *
 * Port: ASCYLIB's stack-optik.c (mstack_optik_insert, _delete) as it is,
 * OPTIK_INTEGER; the version's load ordered before the top's (OPTIK_READ),
 * which x86 gives for free; nodes from a bump pool, never reused.
 *
 * Workload and check (as as_treiber): every hart pushes AS_OPS items, its id
 * and a sequence number, and pops about as many; then hart 0 drains the
 * stack. Every item must come out exactly once.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"
#include "as_optik.h"

typedef struct mstack_node {
    int64_t key;
    int64_t val;
    struct mstack_node *next;
    uint8_t padding[64 - 24];
} mstack_node_t;

static struct {
    mstack_node_t *volatile top;
    optik_t lock;
    uint8_t padding2[64 - 16];
} qu __attribute__((aligned(64)));

DEFINE_POOL(nodes, mstack_node_t, NHARTS * AS_OPS + 8);

static mstack_node_t *mstack_new_node(int64_t key, int64_t val, mstack_node_t *next)
{
    mstack_node_t *n = (mstack_node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    return n;
}

static int mstack_optik_insert(int64_t key, int64_t val)
{
    mstack_node_t *node = mstack_new_node(key, val, NULL);
    while (1) {
        optik_t version = OPTIK_READ(qu.lock);
        node->next = qu.top;
        if (optik_trylock_version(&qu.lock, version)) {
            qu.top = node;
            optik_unlock(&qu.lock);
            break;
        }
        DO_PAUSE();
    }
    return 1;
}

static int64_t mstack_optik_delete(void)
{
    mstack_node_t *top;
    while (1) {
        optik_t version = OPTIK_READ(qu.lock);
        top = qu.top;
        if (top == NULL) return 0;
        if (optik_trylock_version(&qu.lock, version)) {
            qu.top = top->next;
            optik_unlock(&qu.lock);
            break;
        }
        DO_PAUSE();
    }
    return top->val;
}

#define ITEM(h, i) ((int64_t)(((uint64_t)((h) + 1) << 32) | (uint64_t)(i)))
static uint8_t seen[NHARTS][AS_OPS];
static volatile int64_t bad;

static void got(int64_t v)
{
    int p = (int)((uint64_t)v >> 32) - 1, i = (int)(v & 0xffffffff);
    if (p < 0 || p >= NHARTS || i >= AS_OPS) { bad = 1; return; }
    seen[p][i]++;
}

int main(void)
{
    int h = hartid();
    if (h == 0) { qu.top = NULL; optik_init(&qu.lock); }
    bsync();
    uint64_t s = 0x2545f4914f6cdd1dULL * (uint64_t)(h + 3);
    int pushed = 0;
    while (pushed < AS_OPS) {
        if (bench_rand(&s) & 1) { mstack_optik_insert(0, ITEM(h, pushed)); pushed++; }
        else { int64_t v = mstack_optik_delete(); if (v) got(v); }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = mstack_optik_delete(); if (v) got(v); }
    bsync();
    if (h != 0) BENCH_END(1);
    for (int64_t v; (v = mstack_optik_delete()) != 0;) got(v);
    int ok = !bad && !optik_is_locked(qu.lock);
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
