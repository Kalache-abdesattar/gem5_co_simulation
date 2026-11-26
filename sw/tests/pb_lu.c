/*
 * pb_lu — PolyBench/C 4.2.1 lu, MINI dataset, on NHARTS harts.
 *
 * LU decomposition without pivoting, in place.
 * Parallel: right-looking: at step k each hart scales and updates its rows below k. Each element sees the same operations in the same order as PolyBench's row-by-row loop, so the bits are PolyBench's too.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double A[N][N]; } data_t;
static data_t P, R;
static double Bscratch[N][N];

// PolyBench's input: a lower-triangular matrix times its transpose.
static void spd(double A[N][N], double B[N][N])
{
    for (int i = 0; i < N; i++) {
        for (int j = 0; j <= i; j++) A[i][j] = (double)(-j % N) / N + 1;
        for (int j = i+1; j < N; j++) A[i][j] = 0;
        A[i][i] = 1;
    }
    for (int r = 0; r < N; ++r) for (int s = 0; s < N; ++s) B[r][s] = 0;
    for (int t = 0; t < N; ++t) for (int r = 0; r < N; ++r) for (int s = 0; s < N; ++s) B[r][s] += A[r][t] * A[s][t];
    for (int r = 0; r < N; ++r) for (int s = 0; s < N; ++s) A[r][s] = B[r][s];
}

static void init(data_t *d) { spd(d->A, Bscratch); }

static void kernel(data_t *d, int par)
{
    for (int k = 0; k < N; k++) {
        PFOR(i, k + 1, N, par) {
            d->A[i][k] /= d->A[k][k];
            for (int j = k + 1; j < N; j++) d->A[i][j] -= d->A[i][k] * d->A[k][j];
        }
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
