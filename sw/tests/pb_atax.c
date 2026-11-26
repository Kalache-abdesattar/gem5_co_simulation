/*
 * pb_atax — PolyBench/C 4.2.1 atax, MINI dataset, on NHARTS harts.
 *
 * y := A^T (A x).
 * Parallel: rows of tmp, then elements of y (each summed over i in order, as the original).
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 38
#define N 42
typedef struct { double A[M][N], x[N], y[N], tmp[M]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    double fn = (double)N;
    for (int i = 0; i < N; i++) d->x[i] = 1 + (i / fn);
    for (int i = 0; i < M; i++) for (int j = 0; j < N; j++) d->A[i][j] = (double)((i+j) % N) / (5*M);
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, M, par) {
        d->tmp[i] = 0.0;
        for (int j = 0; j < N; j++) d->tmp[i] = d->tmp[i] + d->A[i][j] * d->x[j];
    }
    psync(par);
    PFOR(j, 0, N, par) {
        d->y[j] = 0;
        for (int i = 0; i < M; i++) d->y[j] = d->y[j] + d->A[i][j] * d->tmp[i];
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
