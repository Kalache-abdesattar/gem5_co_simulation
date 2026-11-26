/*
 * pb_gesummv — PolyBench/C 4.2.1 gesummv, MINI dataset, on NHARTS harts.
 *
 * y := alpha A x + beta B x.
 * Parallel: elements of y.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 30
typedef struct { double alpha, beta, A[N][N], B[N][N], tmp[N], x[N], y[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 1.5; d->beta = 1.2;
    for (int i = 0; i < N; i++) {
        d->x[i] = (double)(i % N) / N;
        for (int j = 0; j < N; j++) {
            d->A[i][j] = (double)((i*j+1) % N) / N;
            d->B[i][j] = (double)((i*j+2) % N) / N;
        }
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, N, par) {
        d->tmp[i] = 0.0;
        d->y[i] = 0.0;
        for (int j = 0; j < N; j++) {
            d->tmp[i] = d->A[i][j] * d->x[j] + d->tmp[i];
            d->y[i] = d->B[i][j] * d->x[j] + d->y[i];
        }
        d->y[i] = d->alpha * d->tmp[i] + d->beta * d->y[i];
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
