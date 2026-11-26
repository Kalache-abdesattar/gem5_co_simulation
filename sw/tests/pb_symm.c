/*
 * pb_symm — PolyBench/C 4.2.1 symm, MINI dataset, on NHARTS harts.
 *
 * C := alpha A B + beta C, A symmetric (its lower triangle stored).
 * Parallel: columns of C: each hart writes every row, in its own columns, so harts share each row's lines.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 20
#define N 30
typedef struct { double alpha, beta, C[M][N], A[M][M], B[M][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 1.5; d->beta = 1.2;
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            d->C[i][j] = (double)((i+j) % 100) / M;
            d->B[i][j] = (double)((N+i-j) % 100) / M;
        }
    for (int i = 0; i < M; i++) {
        for (int j = 0; j <= i; j++) d->A[i][j] = (double)((i+j) % 100) / M;
        for (int j = i+1; j < M; j++) d->A[i][j] = -999;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(j, 0, N, par)
        for (int i = 0; i < M; i++) {
            double temp2 = 0;
            for (int k = 0; k < i; k++) {
                d->C[k][j] += d->alpha*d->B[i][j] * d->A[i][k];
                temp2 += d->B[k][j] * d->A[i][k];
            }
            d->C[i][j] = d->beta * d->C[i][j] + d->alpha*d->B[i][j] * d->A[i][i] + d->alpha * temp2;
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
