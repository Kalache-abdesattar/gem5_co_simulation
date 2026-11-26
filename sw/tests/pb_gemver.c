/*
 * pb_gemver — PolyBench/C 4.2.1 gemver, MINI dataset, on NHARTS harts.
 *
 * A += u1 v1^T + u2 v2^T; x := beta A^T y + z; w := alpha A x.
 * Parallel: rows of A; elements of x; elements of w; barriers between.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double alpha, beta, A[N][N], u1[N], v1[N], u2[N], v2[N], w[N], x[N], y[N], z[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    double fn = N;
    d->alpha = 1.5; d->beta = 1.2;
    for (int i = 0; i < N; i++) {
        d->u1[i] = i;
        d->u2[i] = ((i+1)/fn)/2.0;
        d->v1[i] = ((i+1)/fn)/4.0;
        d->v2[i] = ((i+1)/fn)/6.0;
        d->y[i] = ((i+1)/fn)/8.0;
        d->z[i] = ((i+1)/fn)/9.0;
        d->x[i] = 0.0;
        d->w[i] = 0.0;
        for (int j = 0; j < N; j++) d->A[i][j] = (double)(i*j % N) / N;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, N, par) for (int j = 0; j < N; j++) d->A[i][j] = d->A[i][j] + d->u1[i] * d->v1[j] + d->u2[i] * d->v2[j];
    psync(par);
    PFOR(i, 0, N, par) for (int j = 0; j < N; j++) d->x[i] = d->x[i] + d->beta * d->A[j][i] * d->y[j];
    PFOR(i, 0, N, par) d->x[i] = d->x[i] + d->z[i];
    psync(par);
    PFOR(i, 0, N, par) for (int j = 0; j < N; j++) d->w[i] = d->w[i] + d->alpha * d->A[i][j] * d->x[j];
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
