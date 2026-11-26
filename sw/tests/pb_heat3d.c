/*
 * pb_heat3d — PolyBench/C 4.2.1 heat3d, MINI dataset, on NHARTS harts.
 *
 * 3-D heat equation, TSTEPS steps.
 * Parallel: planes i of each half-step; a barrier after each.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define TSTEPS 20
#define N 10
typedef struct { double A[N][N][N], B[N][N][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) for (int k = 0; k < N; k++)
        d->A[i][j][k] = d->B[i][j][k] = (double)(i + j + (N-k)) * 10 / (N);
}

#define STEP(X, Y)                                                                             \
    PFOR(i, 1, N - 1, par) for (int j = 1; j < N-1; j++) for (int k = 1; k < N-1; k++)        \
        d->Y[i][j][k] = 0.125 * (d->X[i+1][j][k] - 2.0 * d->X[i][j][k] + d->X[i-1][j][k])      \
                      + 0.125 * (d->X[i][j+1][k] - 2.0 * d->X[i][j][k] + d->X[i][j-1][k])      \
                      + 0.125 * (d->X[i][j][k+1] - 2.0 * d->X[i][j][k] + d->X[i][j][k-1])      \
                      + d->X[i][j][k];                                                         \
    psync(par);

static void kernel(data_t *d, int par)
{
    for (int t = 1; t <= TSTEPS; t++) { STEP(A, B) STEP(B, A) }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
