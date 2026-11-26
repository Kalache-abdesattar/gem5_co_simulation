/*
 * pb_bicg — PolyBench/C 4.2.1 bicg, MINI dataset, on NHARTS harts.
 *
 * s := r^T A, q := A p (BiCG's two products).
 * Parallel: elements of s, then elements of q.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 38
#define N 42
typedef struct { double A[N][M], s[M], q[N], p[M], r[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < M; i++) d->p[i] = (double)(i % M) / M;
    for (int i = 0; i < N; i++) {
        d->r[i] = (double)(i % N) / N;
        for (int j = 0; j < M; j++) d->A[i][j] = (double)(i*(j+1) % N) / N;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(j, 0, M, par) {
        d->s[j] = 0;
        for (int i = 0; i < N; i++) d->s[j] = d->s[j] + d->r[i] * d->A[i][j];
    }
    PFOR(i, 0, N, par) {
        d->q[i] = 0.0;
        for (int j = 0; j < M; j++) d->q[i] = d->q[i] + d->A[i][j] * d->p[j];
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
