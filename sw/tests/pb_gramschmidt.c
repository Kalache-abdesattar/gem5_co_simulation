/*
 * pb_gramschmidt — PolyBench/C 4.2.1 gramschmidt, MINI dataset, on NHARTS harts.
 *
 * QR decomposition by modified Gram-Schmidt.
 * Parallel: at step k hart 0 takes the norm, each hart a share of column k of Q, then a share of the columns after k.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define M 20
#define N 30
typedef struct { double A[M][N], R[N][N], Q[M][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < M; i++) for (int j = 0; j < N; j++) { d->A[i][j] = (((double)((i*j) % M) / M )*100) + 10; d->Q[i][j] = 0.0; }
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) d->R[i][j] = 0.0;
}

static void kernel(data_t *d, int par)
{
    for (int k = 0; k < N; k++) {
        if (!par || hartid() == 0) {
            double nrm = 0.0;
            for (int i = 0; i < M; i++) nrm += d->A[i][k] * d->A[i][k];
            d->R[k][k] = bm_sqrt(nrm);
        }
        psync(par);
        PFOR(i, 0, M, par) d->Q[i][k] = d->A[i][k] / d->R[k][k];
        psync(par);
        PFOR(j, k + 1, N, par) {
            d->R[k][j] = 0.0;
            for (int i = 0; i < M; i++) d->R[k][j] += d->Q[i][k] * d->A[i][j];
            for (int i = 0; i < M; i++) d->A[i][j] = d->A[i][j] - d->Q[i][k] * d->R[k][j];
        }
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
