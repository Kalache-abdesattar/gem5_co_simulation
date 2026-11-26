/*
 * pb_correlation — PolyBench/C 4.2.1 correlation, MINI dataset, on NHARTS harts.
 *
 * the correlation matrix of N samples of M variables.
 * Parallel: means and standard deviations by column; normalising by row; correlations by row, mirrored.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 28
#define N 32
typedef struct { double float_n, data[N][M], corr[M][M], mean[M], stddev[M]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->float_n = (double)N;
    for (int i = 0; i < N; i++) for (int j = 0; j < M; j++) d->data[i][j] = (double)(i*j)/M + i;
}

static void kernel(data_t *d, int par)
{
    const double eps = 0.1;
    PFOR(j, 0, M, par) {
        d->mean[j] = 0.0;
        for (int i = 0; i < N; i++) d->mean[j] += d->data[i][j];
        d->mean[j] /= d->float_n;
        d->stddev[j] = 0.0;
        for (int i = 0; i < N; i++) d->stddev[j] += (d->data[i][j] - d->mean[j]) * (d->data[i][j] - d->mean[j]);
        d->stddev[j] /= d->float_n;
        d->stddev[j] = bm_sqrt(d->stddev[j]);
        d->stddev[j] = d->stddev[j] <= eps ? 1.0 : d->stddev[j];
    }
    psync(par);
    PFOR(i, 0, N, par)
        for (int j = 0; j < M; j++) {
            d->data[i][j] -= d->mean[j];
            d->data[i][j] /= bm_sqrt(d->float_n) * d->stddev[j];
        }
    psync(par);
    PFOR(i, 0, M - 1, par) {
        d->corr[i][i] = 1.0;
        for (int j = i+1; j < M; j++) {
            d->corr[i][j] = 0.0;
            for (int k = 0; k < N; k++) d->corr[i][j] += (d->data[k][i] * d->data[k][j]);
            d->corr[j][i] = d->corr[i][j];
        }
    }
    if (hartid() == 0) d->corr[M-1][M-1] = 1.0;
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
