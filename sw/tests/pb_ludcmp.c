/*
 * pb_ludcmp — PolyBench/C 4.2.1 ludcmp, MINI dataset, on NHARTS harts.
 *
 * LU decomposition, then forward and back substitution: A x = b.
 * Parallel: the decomposition right-looking as pb_lu; the substitutions on hart 0.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double A[N][N], b[N], x[N], y[N]; } data_t;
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

static void init(data_t *d)
{
    double fn = N;
    for (int i = 0; i < N; i++) { d->x[i] = 0; d->y[i] = 0; d->b[i] = (i+1)/fn/2.0 + 4; }
    spd(d->A, Bscratch);
}

static void kernel(data_t *d, int par)
{
    for (int k = 0; k < N; k++) {
        PFOR(i, k + 1, N, par) {
            d->A[i][k] /= d->A[k][k];
            for (int j = k + 1; j < N; j++) d->A[i][j] -= d->A[i][k] * d->A[k][j];
        }
        psync(par);
    }
    if (hartid() == 0) {
        for (int i = 0; i < N; i++) {
            double w = d->b[i];
            for (int j = 0; j < i; j++) w -= d->A[i][j] * d->y[j];
            d->y[i] = w;
        }
        for (int i = N-1; i >= 0; i--) {
            double w = d->y[i];
            for (int j = i+1; j < N; j++) w -= d->A[i][j] * d->x[j];
            d->x[i] = w / d->A[i][i];
        }
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
