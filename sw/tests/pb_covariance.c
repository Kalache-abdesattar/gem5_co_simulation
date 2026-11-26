/*
 * pb_covariance — PolyBench/C 4.2.1 covariance, MINI dataset, on NHARTS harts.
 *
 * the covariance matrix of N samples of M variables.
 * Parallel: the means by column; centring by row; the covariances by row of the upper triangle, each also writing its mirror in the others' rows.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 28
#define N 32
typedef struct { double float_n, data[N][M], cov[M][M], mean[M]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->float_n = (double)N;
    for (int i = 0; i < N; i++) for (int j = 0; j < M; j++) d->data[i][j] = ((double)i*j) / M;
}

static void kernel(data_t *d, int par)
{
    PFOR(j, 0, M, par) {
        d->mean[j] = 0.0;
        for (int i = 0; i < N; i++) d->mean[j] += d->data[i][j];
        d->mean[j] /= d->float_n;
    }
    psync(par);
    PFOR(i, 0, N, par) for (int j = 0; j < M; j++) d->data[i][j] -= d->mean[j];
    psync(par);
    PFOR(i, 0, M, par)
        for (int j = i; j < M; j++) {
            d->cov[i][j] = 0.0;
            for (int k = 0; k < N; k++) d->cov[i][j] += d->data[k][i] * d->data[k][j];
            d->cov[i][j] /= (d->float_n - 1.0);
            d->cov[j][i] = d->cov[i][j];
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
