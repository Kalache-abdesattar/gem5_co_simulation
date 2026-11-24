// Threads sharing lines with plain loads, stores and fences only -- gem5's CHI
// caches do not make x86's locked instructions atomic. A bakery lock over a
// struct, false sharing, a ring of mailboxes, message passing and IRIW litmus
// tests, read-shared tables, and private arrays bigger than the caches. The
// exit code is the number of parts that failed.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MAXT 8
#define LINE __attribute__((aligned(64)))
static int NT = 2, N = 50, KB = 4;

#define cc()    __asm__ volatile("" ::: "memory")
#if defined(__x86_64__)
#define fence() __asm__ volatile("mfence" ::: "memory")
#else
#define fence() __sync_synchronize()
#endif
#define LD(x)    (*(volatile __typeof__(x) *)&(x))
#define ST(x, v) (*(volatile __typeof__(x) *)&(x) = (v))

static int  number[MAXT * 16] LINE, choosing[MAXT * 16] LINE;
static struct { long a, b, c[6]; } shared LINE;
static int  falsely[64] LINE;
static struct { int v[15]; int flag; } box[MAXT] LINE;       // data and flag in one line
static int  apart[MAXT][16] LINE, aflag[MAXT * 16] LINE;     // and in two
static int  seen[MAXT * 16] LINE;
static int  x LINE, y LINE, rx[MAXT * 16] LINE;
static int  round_[MAXT * 16] LINE;
static int  table[256] LINE;
static int  up[MAXT * 16] LINE;
static int  bad[MAXT * 16] LINE;
static uint32_t *priv[MAXT];

static void lock(int i)
{
    ST(choosing[i * 16], 1);
    fence();
    int m = 0;
    for (int j = 0; j < NT; ++j) { int k = LD(number[j * 16]); if (k > m) m = k; }
    ST(number[i * 16], m + 1);
    fence();
    ST(choosing[i * 16], 0);
    fence();
    for (int j = 0; j < NT; ++j) {
        if (j == i) continue;
        while (LD(choosing[j * 16])) ;
        for (;;) {
            int k = LD(number[j * 16]);
            if (k == 0 || k > m + 1 || (k == m + 1 && j > i)) break;
        }
    }
    fence();
}
static void unlock(int i) { cc(); fence(); ST(number[i * 16], 0); }

static void meet(int *f, int id, int v)
{
    ST(f[id * 16], v);
    for (int j = 0; j < NT; ++j) while (LD(f[j * 16]) < v) ;
    fence();
}

static void *work(void *arg)
{
    int id = (int)(intptr_t)arg, prev = (id + NT - 1) % NT;
    meet(up, id, 1);
    for (int i = 0; i < N; ++i) {
        lock(id);
        long v = LD(shared.a);
        ST(shared.a, v + 1);
        ST(shared.b, LD(shared.b) + v + 1);
        for (int k = 0; k < 6; ++k) ST(shared.c[k], LD(shared.c[k]) + k);
        unlock(id);
    }
    for (int i = 0; i < N; ++i) {
        ST(falsely[id], LD(falsely[id]) + 1);
        ST(falsely[16 + id], LD(falsely[16 + id]) + 2);
        ST(falsely[63 - id], LD(falsely[63 - id]) + 3);
    }
    meet(up, id, 2);
    for (int i = 1; i <= N; ++i) {
        for (int k = 0; k < 15; ++k) ST(box[id].v[k], i * 100 + k + id);
        cc();
        ST(box[id].flag, i);
        for (int k = 0; k < 16; ++k) ST(apart[id][k], i * 1000 + k + id);
        cc();
        ST(aflag[id * 16], i);
        while (LD(box[prev].flag) < i) ;
        cc();
        for (int k = 0; k < 15; ++k) if (LD(box[prev].v[k]) != i * 100 + k + prev) bad[id * 16] |= 1;
        while (LD(aflag[prev * 16]) < i) ;
        cc();
        for (int k = 0; k < 16; ++k) if (LD(apart[prev][k]) != i * 1000 + k + prev) bad[id * 16] |= 2;
        fence();
        ST(seen[prev * 16], i);
        while (LD(seen[id * 16]) < i) ;
        cc();
    }
    meet(up, id, 3);
    // Independent reads of independent writes: 0 writes x, 1 writes y, the
    // others read both, in opposite orders; with a count in each, a later read
    // must never see less. Two readers must not disagree about the order.
    for (int i = 1; i <= N; ++i) {
        if (id == 0) ST(x, i);
        else if (id == 1) ST(y, i);
        else if (id & 1) { int a = LD(x); fence(); int b = LD(y); fence(); if (LD(x) < a || LD(y) < b) bad[id * 16] |= 4; }
        else             { int b = LD(y); fence(); int a = LD(x); fence(); if (LD(x) < a || LD(y) < b) bad[id * 16] |= 4; }
        if (id < 2) fence();
    }
    meet(up, id, 4);
    // Store buffering, with fences: both reading 0 is forbidden.
    for (int i = 1; i <= N; ++i) {
        if (id < 2) {
            int *mine = id ? &y : &x, *other = id ? &x : &y;
            ST(*mine, 1000000 + i);
            fence();
            rx[id * 16] = LD(*other) >= 1000000 + i;
            meet(round_, id, 2 * i);
            if (NT >= 2 && !LD(rx[0]) && !LD(rx[16])) bad[id * 16] |= 8;
            meet(round_, id, 2 * i + 1);
        } else {
            meet(round_, id, 2 * i);
            meet(round_, id, 2 * i + 1);
        }
    }
    meet(up, id, 5);
    for (int r = 0; r < 3; ++r) {                 // read-shared, rewritten by one
        if (id == r % NT) for (int i = 0; i < 256; ++i) ST(table[i], r * 1000 + i);
        meet(up, id, 6 + 2 * r);
        for (int i = 0; i < 256; ++i) if (LD(table[i]) != r * 1000 + i) bad[id * 16] |= 16;
        meet(up, id, 7 + 2 * r);
    }
    uint32_t *a = priv[id], h = 0, g = 0;
    int n = KB * 256;
    for (int i = 0; i < n; ++i) a[i] = (uint32_t)(i * 2654435761u + id);
    for (int i = 0; i < n; ++i) h = h * 31 + a[i];
    for (int i = 0; i < n; ++i) g = g * 31 + (uint32_t)(i * 2654435761u + id);
    if (h != g) bad[id * 16] |= 32;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1) NT = atoi(argv[1]);
    if (argc > 2) N = atoi(argv[2]);
    if (argc > 3) KB = atoi(argv[3]);
    if (NT < 1 || NT > MAXT) return 100;
    pthread_t t[MAXT];
    for (int i = 0; i < NT; ++i) priv[i] = malloc(KB * 1024);
    for (int i = 1; i < NT; ++i) pthread_create(&t[i], 0, work, (void *)(intptr_t)i);
    work((void *)0);
    for (int i = 1; i < NT; ++i) pthread_join(t[i], 0);
    int r = 0;
    long m = (long)NT * N;
    if (shared.a != m || shared.b != m * (m + 1) / 2) { r++; printf("locked: %ld %ld\n", shared.a, shared.b); }
    for (int k = 0; k < 6; ++k) if (shared.c[k] != m * k) { r++; printf("locked c[%d]: %ld\n", k, shared.c[k]); }
    for (int i = 0; i < NT; ++i)
        if (falsely[i] != N || falsely[16 + i] != 2 * N || falsely[63 - i] != 3 * N) { r++; printf("false sharing %d: %d %d %d\n", i, falsely[i], falsely[16 + i], falsely[63 - i]); }
    for (int i = 0; i < NT; ++i) if (bad[i * 16]) { r++; printf("thread %d: parts %x\n", i, bad[i * 16]); }
    printf("mt_plain %d threads, %d rounds: %s\n", NT, N, r ? "WRONG" : "right");
    return r;
}
