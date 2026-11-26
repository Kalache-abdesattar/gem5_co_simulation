/*
 * pb_trmm — PolyBench/C 4.2.1 trmm, MINI dataset, on NHARTS harts.
 *
 * B := alpha A^T B, A unit lower triangular.
 * Parallel: columns of B (every row's lines shared).
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 20
#define N 30
typedef struct { double alpha, A[M][M], B[M][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 1.5;
    for (int i = 0; i < M; i++) {
        for (int j = 0; j < i; j++) d->A[i][j] = (double)((i+j) % M)/M;
        d->A[i][i] = 1.0;
        for (int j = 0; j < N; j++) d->B[i][j] = (double)((N+(i-j)) % N)/N;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(j, 0, N, par)
        for (int i = 0; i < M; i++) {
            for (int k = i+1; k < M; k++) d->B[i][j] += d->A[k][i] * d->B[k][j];
            d->B[i][j] = d->alpha * d->B[i][j];
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
