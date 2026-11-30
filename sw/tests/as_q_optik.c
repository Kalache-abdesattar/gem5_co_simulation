/*
 * as_q_optik — the OPTIK queue with an overflow list (ASCYLIB queue-optik3),
 * on NHARTS harts.
 *
 * A singly linked list with a dummy head, the head and the tail each under
 * a ticket OPTIK lock (sw/include/as_optik.h, OPTIK_TICKET: {version,
 * ticket} in one word). Dequeue reads the head's version and the head, then
 * locks only if the version has not moved: one CAS of all 64 bits validates
 * and locks. Enqueue takes the tail's ticket lock (a 32-bit fetch-and-add on
 * the word's upper half); but when more than two harts already queue for
 * it, it pushes its node on an overflow list instead (an atomic swap): the
 * first to push there takes the lock and links the whole list in one go,
 * the others wait until it has taken it. So the word sees 32- and 64-bit
 * atomics and plain 32-bit stores, and the overflow path needs four harts
 * or more.
 *
 * Port: ASCYLIB's queue-optik3 (queue_optik_insert, _delete, queue_new) as
 * it is, OPTIK_TICKET as its Makefile builds it; SWAP_PTR an amoswap; the
 * head's version ordered before the head's load (OPTIK_READ); nodes from a
 * bump pool, never reused.
 *
 * Workload and check (as as_msqueue): every hart enqueues AS_OPS items, its
 * id and a sequence number, and dequeues about as many; hart 0 drains the
 * rest. Every item must come out exactly once, and each hart must see each
 * producer's items in order.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#define OPTIK_VERSION 0   /* OPTIK_TICKET */
#include "as_set.h"
#include "as_optik.h"

typedef struct queue_node {
    int64_t key;
    int64_t val;
    struct queue_node *volatile next;
} queue_node_t;

static struct {
    queue_node_t *volatile head;
    optik_t head_lock;
    uint8_t padding1[64 - 16];
    queue_node_t *volatile tail;
    optik_t tail_lock;
    uint8_t padding2[64 - 16];
    volatile queue_node_t *volatile overflow;
    uint8_t padding3[64 - 8];
} qu __attribute__((aligned(64)));

DEFINE_POOL(nodes, queue_node_t, NHARTS * AS_OPS + 8);

static queue_node_t *queue_new_node(int64_t key, int64_t val, queue_node_t *next)
{
    queue_node_t *n = (queue_node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    return n;
}

static inline queue_node_t *swap_ptr(volatile queue_node_t *volatile *p, queue_node_t *v)
{
    queue_node_t *old;
    __asm__ volatile("amoswap.d.aqrl %0, %2, (%1)" : "=r"(old) : "r"(p), "r"(v) : "memory");
    return old;
}

static int queue_optik_insert(int64_t key, int64_t val)
{
    queue_node_t *node = queue_new_node(key, val, NULL);
    if (optik_num_queued(qu.tail_lock) > 2) {
        node->next = swap_ptr(&qu.overflow, node);
        if (node->next == NULL) {
            optik_lock_backoff(&qu.tail_lock);
            queue_node_t *oh = swap_ptr(&qu.overflow, NULL);
            qu.tail->next = oh;
            qu.tail = node;
            optik_unlock(&qu.tail_lock);
        } else {
            volatile queue_node_t *qn;
            do {
                qn = qu.overflow;
                cpause(16);
            } while (qn != NULL);
        }
        return 1;
    }
    optik_lock_backoff(&qu.tail_lock);
    qu.tail->next = node;
    qu.tail = node;
    optik_unlock(&qu.tail_lock);
    return 1;
}

static int64_t queue_optik_delete(void)
{
restart:;
    const optik_t version = OPTIK_READ(qu.head_lock);
    const queue_node_t *node = qu.head;
    const queue_node_t *head_new = node->next;
    if (head_new == NULL) return 0;
    if (!optik_trylock_version(&qu.head_lock, version)) {
        DO_PAUSE();
        goto restart;
    }
    qu.head = (queue_node_t *)head_new;
    optik_unlock(&qu.head_lock);
    return head_new->val;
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
    seen[p][i]++;
}

int main(void)
{
    int h = hartid();
    if (h == 0) {
        queue_node_t *dummy = queue_new_node(0, 0, NULL);
        qu.head = dummy; qu.tail = dummy; qu.overflow = NULL;
        optik_init(&qu.head_lock); optik_init(&qu.tail_lock);
        for (int c = 0; c < NHARTS; c++) for (int p = 0; p < NHARTS; p++) last_seq[c][p] = -1;
    }
    bsync();
    uint64_t s = 0x2545f4914f6cdd1dULL * (uint64_t)(h + 1);
    int produced = 0;
    while (produced < AS_OPS) {
        if (bench_rand(&s) & 1) { queue_optik_insert(0, ITEM(h, produced)); produced++; }
        else { int64_t v = queue_optik_delete(); if (v) got(h, v); }
    }
    for (int i = 0; i < AS_OPS / 2; i++) { int64_t v = queue_optik_delete(); if (v) got(h, v); }
    bsync();
    if (h != 0) BENCH_END(1);
    for (int64_t v; (v = queue_optik_delete()) != 0;) got(0, v);
    int ok = !order_bad && qu.overflow == NULL && !optik_is_locked(qu.head_lock) && !optik_is_locked(qu.tail_lock);
    for (int p = 0; p < NHARTS; p++) for (int i = 0; i < AS_OPS; i++) ok &= seen[p][i] == 1;
    BENCH_END(ok);
}

static void set_init(void) {}
static int  set_insert(int64_t k) { (void)k; return 0; }
static int  set_delete(int64_t k) { (void)k; return 0; }
static int  set_find(int64_t k)   { (void)k; return 0; }
static long set_size(void)        { return 0; }
static int  set_sane(void)        { return 1; }
