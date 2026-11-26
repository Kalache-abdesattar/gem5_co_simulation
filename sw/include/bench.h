// bench.h — the runtime of the ported benchmarks (sw/tests/pb_*, sp_*, npb_*,
// ps_*): NHARTS harts, a barrier, each hart's share of a loop, the end.
//
// A benchmark runs its kernel on every hart, then hart 0 checks the result,
// usually against the same kernel run again on hart 0 alone: the parallel run
// is right only if every hart saw what the others wrote, which is what the
// HN-F is for. Inputs are small (a co-simulated cycle is slow).
#pragma once
#include <stdint.h>
#include "cosim.h"
#include "conc.h"
#include "bmath.h"

// syscalls.c has memcpy and memset; GCC may also call memmove for a loop.
void *memmove(void *dst, const void *src, unsigned long n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) for (unsigned long i = 0; i < n; i++) d[i] = s[i];
    else for (unsigned long i = n; i-- > 0;) d[i] = s[i];
    return dst;
}

static conc_barrier_t bench_bar;
static int64_t bench_sense[NHARTS * 8] __attribute__((aligned(64)));   // a line per hart

// Every hart waits for every other.
static inline void bsync(void)
{
    int h = hartid();
    bench_sense[h * 8] ^= 1;
    barrier_wait(&bench_bar, bench_sense[h * 8]);
}

// This hart's share [lo, hi) of [0, n), or of [a, b).
static inline void span(int n, int *lo, int *hi)
{
    int h = hartid();
    *lo = (int)((int64_t)n * h / NHARTS);
    *hi = (int)((int64_t)n * (h + 1) / NHARTS);
}
static inline void span2(int a, int b, int *lo, int *hi)
{
    span(b - a, lo, hi);
    *lo += a;  *hi += a;
}

// A kernel written once, run two ways: par = 1 on every hart, each its share
// of a loop, with barriers between phases; par = 0 on one hart, the whole of
// every loop, no barriers. The two must give the same bits when each element
// is computed in the same order either way.
static inline int plo(int n, int par) { return par ? (int)((int64_t)n * hartid() / NHARTS) : 0; }
static inline int phi(int n, int par) { return par ? (int)((int64_t)n * (hartid() + 1) / NHARTS) : n; }
static inline void psync(int par) { if (par) bsync(); }
#define PFOR(i, a, b, par) \
    for (int i = (a) + plo((b) - (a), (par)), i##_end = (a) + phi((b) - (a), (par)); i < i##_end; i++)

// Two blocks of n bytes the same, bit for bit.
static inline int bench_same(const void *a, const void *b, unsigned long n)
{
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (unsigned long i = 0; i < n; i++) if (p[i] != q[i]) return 0;
    return 1;
}

// The usual shape: P is computed by every hart, R by hart 0 alone afterwards;
// they must agree. init(d) fills d, kernel(d, par) runs the kernel.
#define BENCH_PAR_VS_SEQ(T, P, R, init, kernel)                     \
    do {                                                            \
        if (hartid() == 0) init(&P);                                \
        bsync();                                                    \
        kernel(&P, 1);                                              \
        bsync();                                                    \
        if (hartid() == 0) { init(&R); kernel(&R, 0); }             \
        BENCH_END(bench_same(&P, &R, sizeof(T)));                   \
    } while (0)

// The end: hart 0 passes or fails the run, the others wait to be stopped.
static inline __attribute__((noreturn)) void bench_end(int ok, int line)
{
    if (hartid() == 0) {
        if (ok) cosim_pass();
        cosim_fail(line);
    }
    for (;;) __asm__ volatile("wfi");
}
#define BENCH_END(ok) bench_end((ok), __LINE__)

// A deterministic generator for inputs, the same on every hart.
static inline uint64_t bench_rand(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}
