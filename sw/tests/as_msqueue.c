/*
 * as_msqueue — Michael and Scott's lock-free FIFO queue (ASCYLIB
 * queue-ms_lf), on NHARTS harts.
 *
 * A singly linked list with a dummy head; enqueue CASes the last node's
 * next, then swings the tail; dequeue swings the head; either helps a
 * lagging tail along.
 *
 * Port: ASCYLIB's queue-ms.c (queue_ms_insert, queue_ms_delete) as it is;
 * CAS_PTR from LR/SC; nodes from a bump pool, never reused. x86 keeps loads
 * in order and RISC-V doesn't: LD_ORDER between the loads the algorithm
 * reads in turn (head, tail, next, head again), else a hart may see
 * head != tail and a NULL next, and swing head to NULL: having read tail
 * before head, or next before tail (found on 8 out-of-order harts).
 *
 * Workload and check: every hart enqueues AS_OPS items, its id and a
 * sequence number, and dequeues about as many, recording what it got; then
 * hart 0 drains the queue. Every item must come out exactly once, and each
 * hart must have got any one producer's items in the order produced (FIFO).
 *
 * Reference: M. M. Michael, M. L. Scott, "Simple, fast, and practical
 * non-blocking and blocking concurrent queue algorithms", PODC 1996.
 */
#include "as_set.h"

typedef struct qnode {
    int64_t key, val;
    struct qnode *volatile next;
    uint8_t pad[64 - 24];
} queue_node_t;

typedef struct {
    queue_node_t *volatile head;
    uint8_t pad1[56];
    queue_node_t *volatile tail;
    uint8_t pad2[56];
} queue_t;

static queue_t qu __attribute__((aligned(64)));
#define LD_ORDER() __asm__ volatile("fence r,r" ::: "memory")
DEFINE_POOL(nodes, queue_node_t, NHARTS * AS_OPS + 8);

static queue_node_t *queue_new_node(int64_t key, int64_t val, queue_node_t *next)
{
    queue_node_t *n = (queue_node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    __asm__ volatile("fence w,w" ::: "memory");
    return n;
}

static void queue_ms_insert(int64_t key, int64_t val)
{
    queue_node_t *node = queue_new_node(key, val, NULL), *tail;
    while (1) {
        tail = qu.tail;
        LD_ORDER();
        queue_node_t *next = tail->next;
        LD_ORDER();
        if (tail == qu.tail) {
            if (next == NULL) {
                if (CAS_PTR(&tail->next, next, node) == next) break;
            } else {
                (void)CAS_PTR(&qu.tail, tail, next);
            }
        }
    }
    (void)CAS_PTR(&qu.tail, tail, node);
}

// 0 if empty, else the item.
static int64_t queue_ms_delete(void)
{
    queue_node_t *next, *head;
    while (1) {
        head = qu.head;
        LD_ORDER();
        queue_node_t *tail = qu.tail;
        LD_ORDER();
        next = head->next;
        LD_ORDER();
        if (head == qu.head) {
            if (head == tail) {
                if (next == NULL) return 0;
                (void)CAS_PTR(&qu.tail, tail, next);
            } else {
                if (CAS_PTR(&qu.head, head, next) == head) break;
            }
        }
    }
    return next->val;
}

#define ITEM(h, i) ((int64_t)(((uint64_t)((h) + 1) << 32) | (uint64_t)(i)))
static uint8_t seen[NHARTS][AS_OPS];
static int64_t last_seq[NHARTS][NHARTS] __attribute__((aligned(64)));   /* [consumer][producer] */
static volatile int64_t order_bad;

static void got(int me, int64_t v)
{
    int p = (int)((uint64_t)v >> 32) - 1, i = (int)(v & 0xffffffff);
    if (p < 0 || p >= NHARTS || i >= AS_OPS) { order_bad = 1; return; }
    if (i <= last_seq[me][p]) order_bad = 1;      /* FIFO per producer, per consumer */
    last_seq[me][p] = i;
    seen[p][i]++;                                 /* a byte each: no two harts share one */
}

int main(void)
{
    int h = hartid();
    if (h == 0) {
        queue_node_t *dummy = queue_new_node(0, 0, NULL);
        qu.head = dummy; qu.tail = dummy;
        for (int c = 0; c < NHARTS; c++) for (int p = 0; p < NHARTS; p++) last_seq[c][p] = -1;
    }
    bsync();
    uint64_t s = 0x2545f4914f6cdd1dULL * (uint64_t)(h + 1);
    int produced = 0;
    while (produced < AS_OPS) {
        if (bench_rand(&s) & 1) { queue_ms_insert(0, ITEM(h, produced)); produced++; }
        else { int64_t v = queue_ms_delete(); if (v) got(h, v); }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = queue_ms_delete(); if (v) got(h, v); }
    bsync();
    if (h != 0) BENCH_END(1);
    for (int64_t v; (v = queue_ms_delete()) != 0;) got(0, v);
    int ok = !order_bad;
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
