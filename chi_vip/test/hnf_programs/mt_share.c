// Needs atomic read-modify-writes: not for x86 on gem5, whose CHI caches do not
// hold a line between the read and the write of a locked instruction.
// Threads that share lines in every way the HN-F has to handle: an atomic
// counter, a spinlock over a struct, false sharing, a producer and consumer
// over a flag, read-mostly data, and private arrays bigger than the caches.
// Each part checks itself; the exit code is the number of parts that failed.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int NT = 2, N = 200, KB = 8;

static _Atomic long counter;
static atomic_flag lock = ATOMIC_FLAG_INIT;
static struct { long a, b, c[6]; } shared __attribute__((aligned(64)));
static int falsely[64] __attribute__((aligned(64)));
static _Atomic int flag[16];
static int box[16][16] __attribute__((aligned(64)));
static const int table[64] = {[0] = 1, [13] = 5, [63] = 7};
static _Atomic int ready, failed;
static pthread_barrier_t bar;

static void spin_lock(void)   { while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) ; }
static void spin_unlock(void) { atomic_flag_clear_explicit(&lock, memory_order_release); }

static void wait_all(_Atomic int *f, int v)
{
    atomic_fetch_add(f, 1);
    while (atomic_load(f) < v) ;
}

static void *work(void *arg)
{
    int id = (int)(intptr_t)arg;
    wait_all(&ready, NT);
    for (int i = 0; i < N; ++i) atomic_fetch_add(&counter, 1);
    for (int i = 0; i < N; ++i) {
        spin_lock();
        long x = shared.a;
        shared.a = x + 1;
        shared.b += shared.a;
        for (int k = 0; k < 6; ++k) shared.c[k] += k;
        spin_unlock();
    }
    for (int i = 0; i < N; ++i) { falsely[id]++; falsely[16 + id] += 2; }
    // A ring of mailboxes: id writes to the next, reads from the last.
    int prev = (id + NT - 1) % NT;
    for (int i = 1; i <= N / 4; ++i) {
        for (int k = 0; k < 16; ++k) box[id][k] = i * 100 + k + id;
        atomic_store_explicit(&flag[id], i, memory_order_release);
        while (atomic_load_explicit(&flag[prev], memory_order_acquire) < i) ;
        for (int k = 0; k < 16; ++k)
            if (box[prev][k] != i * 100 + k + prev) atomic_fetch_add(&failed, 1);
        // the next round's write waits for the reader
        static _Atomic int seen[16];
        atomic_store(&seen[prev], i);
        while (atomic_load(&seen[id]) < i) ;
    }
    long s = 0;
    for (int i = 0; i < N; ++i) s += table[i & 63];
    uint32_t *a = malloc(KB * 1024);
    int n = KB * 256;
    for (int i = 0; i < n; ++i) a[i] = (uint32_t)(i * 2654435761u + id);
    uint32_t h = 0, g = 0;
    for (int i = 0; i < n; ++i) h = h * 31 + a[i];
    for (int i = 0; i < n; ++i) g = g * 31 + (uint32_t)(i * 2654435761u + id);
    free(a);
    return (void *)(intptr_t)((h != g) | (s <= 0) << 1);
}

int main(int argc, char **argv)
{
    if (argc > 1) NT = atoi(argv[1]);
    if (argc > 2) N = atoi(argv[2]);
    if (argc > 3) KB = atoi(argv[3]);
    pthread_t t[16];
    for (int i = 1; i < NT; ++i) pthread_create(&t[i], 0, work, (void *)(intptr_t)i);
    long bad = (long)work((void *)0), r = 0;
    for (int i = 1; i < NT; ++i) { void *p; pthread_join(t[i], &p); bad |= (long)p; }
    if (counter != (long)NT * N) { r++; printf("counter %ld, not %ld\n", (long)counter, (long)NT * N); }
    if (shared.a != (long)NT * N) { r++; printf("locked %ld, not %ld\n", shared.a, (long)NT * N); }
    if (shared.b != (long)NT * N * ((long)NT * N + 1) / 2) { r++; printf("locked sum %ld\n", shared.b); }
    for (int i = 0; i < NT; ++i) if (falsely[i] != N || falsely[16 + i] != 2 * N) { r++; printf("false sharing %d: %d\n", i, falsely[i]); }
    if (failed) { r++; printf("%d wrong in the mailboxes\n", (int)failed); }
    if (bad) { r++; printf("private arrays or table: %ld\n", bad); }
    printf("mt_share %d threads, %d rounds: %s\n", NT, N, r ? "WRONG" : "right");
    return (int)r;
}
