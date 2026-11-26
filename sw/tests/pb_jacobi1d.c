/*
 * pb_jacobi1d — PolyBench/C 4.2.1 jacobi1d, MINI dataset, on NHARTS harts.
 *
 * 1-D Jacobi stencil, TSTEPS sweeps.
 * Parallel: the points of each sweep; a barrier after each.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define TSTEPS 20
#define N 30
typedef struct { double A[N], B[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) { d->A[i] = ((double)i + 2) / N; d->B[i] = ((double)i + 3) / N; }
}

static void kernel(data_t *d, int par)
{
    for (int t = 0; t < TSTEPS; t++) {
        PFOR(i, 1, N - 1, par) d->B[i] = 0.33333 * (d->A[i-1] + d->A[i] + d->A[i + 1]);
        psync(par);
        PFOR(i, 1, N - 1, par) d->A[i] = 0.33333 * (d->B[i-1] + d->B[i] + d->B[i + 1]);
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
