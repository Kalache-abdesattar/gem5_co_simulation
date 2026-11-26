/*
 * pb_mvt — PolyBench/C 4.2.1 mvt, MINI dataset, on NHARTS harts.
 *
 * x1 += A y1, x2 += A^T y2.
 * Parallel: elements of x1 and of x2.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double A[N][N], x1[N], x2[N], y_1[N], y_2[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) {
        d->x1[i] = (double)(i % N) / N;
        d->x2[i] = (double)((i + 1) % N) / N;
        d->y_1[i] = (double)((i + 3) % N) / N;
        d->y_2[i] = (double)((i + 4) % N) / N;
        for (int j = 0; j < N; j++) d->A[i][j] = (double)(i*j % N) / N;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, N, par) for (int j = 0; j < N; j++) d->x1[i] = d->x1[i] + d->A[i][j] * d->y_1[j];
    PFOR(i, 0, N, par) for (int j = 0; j < N; j++) d->x2[i] = d->x2[i] + d->A[j][i] * d->y_2[j];
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
