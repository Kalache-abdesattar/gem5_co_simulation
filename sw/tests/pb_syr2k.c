/*
 * pb_syr2k — PolyBench/C 4.2.1 syr2k, MINI dataset, on NHARTS harts.
 *
 * C := alpha A B^T + alpha B A^T + beta C, lower triangle.
 * Parallel: rows of C.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 20
#define N 30
typedef struct { double alpha, beta, C[N][N], A[N][M], B[N][M]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 1.5; d->beta = 1.2;
    for (int i = 0; i < N; i++)
        for (int j = 0; j < M; j++) {
            d->A[i][j] = (double)((i*j+1)%N) / N;
            d->B[i][j] = (double)((i*j+2)%M) / M;
        }
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) d->C[i][j] = (double)((i*j+3)%N) / M;
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, N, par) {
        for (int j = 0; j <= i; j++) d->C[i][j] *= d->beta;
        for (int k = 0; k < M; k++)
            for (int j = 0; j <= i; j++)
                d->C[i][j] += d->A[j][k]*d->alpha*d->B[i][k] + d->B[j][k]*d->alpha*d->A[i][k];
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
