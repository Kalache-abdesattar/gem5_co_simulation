/*
 * as_treiber — Treiber's lock-free stack (ASCYLIB stack-treiber), on NHARTS
 * harts.
 *
 * One top pointer; push and pop each CAS it, every hart on the same line.
 *
 * Port: ASCYLIB's stack-treiber.c (mstack_treiber_insert, _delete) as it
 * is; CAS_PTR from LR/SC; nodes from a bump pool, never reused, so a pop's
 * CAS cannot succeed on a node that was popped and pushed again (ABA).
 *
 * Workload and check: every hart pushes AS_OPS items, its id and a sequence
 * number, and pops about as many; then hart 0 drains the stack. Every item
 * must come out exactly once.
 *
 * Reference: R. K. Treiber, "Systems programming: coping with parallelism",
 * IBM RJ 5118, 1986.
 */
#include "as_set.h"

typedef struct snode {
    int64_t key, val;
    struct snode *next;
    uint8_t pad[64 - 24];
} mstack_node_t;

static struct { mstack_node_t *volatile top; uint8_t pad[56]; } qu __attribute__((aligned(64)));
DEFINE_POOL(nodes, mstack_node_t, NHARTS * AS_OPS + 8);

static mstack_node_t *mstack_new_node(int64_t key, int64_t val, mstack_node_t *next)
{
    mstack_node_t *n = (mstack_node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    return n;
}

static void mstack_treiber_insert(int64_t key, int64_t val)
{
    mstack_node_t *node = mstack_new_node(key, val, NULL);
    while (1) {
        mstack_node_t *top = qu.top;
        node->next = top;
        __asm__ volatile("fence w,w" ::: "memory");
        if (CAS_PTR(&qu.top, top, node) == top) break;
    }
}

static int64_t mstack_treiber_delete(void)
{
    mstack_node_t *top;
    while (1) {
        top = qu.top;
        if (top == NULL) return 0;
        if (CAS_PTR(&qu.top, top, top->next) == top) break;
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
    bsync();
    uint64_t s = 0x2545f4914f6cdd1dULL * (uint64_t)(h + 3);
    int pushed = 0;
    while (pushed < AS_OPS) {
        if (bench_rand(&s) & 1) { mstack_treiber_insert(0, ITEM(h, pushed)); pushed++; }
        else { int64_t v = mstack_treiber_delete(); if (v) got(v); }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = mstack_treiber_delete(); if (v) got(v); }
    bsync();
    if (h != 0) BENCH_END(1);
    for (int64_t v; (v = mstack_treiber_delete()) != 0;) got(v);
    int ok = !bad;
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
