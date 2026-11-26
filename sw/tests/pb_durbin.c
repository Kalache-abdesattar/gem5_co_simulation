/*
 * pb_durbin — PolyBench/C 4.2.1 durbin, MINI dataset, on NHARTS harts.
 *
 * Toeplitz system solver (Levinson-Durbin recursion).
 * Parallel: at step k hart 0 forms the sum and alpha, the harts share the update of y; three barriers a step.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double r[N], y[N], z[N], alpha, beta; } data_t;
static data_t P, R;

static void init(data_t *d) { for (int i = 0; i < N; i++) d->r[i] = (N+1-i); }

static void kernel(data_t *d, int par)
{
    if (!par || hartid() == 0) { d->y[0] = -d->r[0]; d->beta = 1.0; d->alpha = -d->r[0]; }
    for (int k = 1; k < N; k++) {
        if (!par || hartid() == 0) {
            d->beta = (1-d->alpha*d->alpha)*d->beta;
            double sum = 0.0;
            for (int i = 0; i < k; i++) sum += d->r[k-i-1]*d->y[i];
            d->alpha = - (d->r[k] + sum)/d->beta;
        }
        psync(par);
        PFOR(i, 0, k, par) d->z[i] = d->y[i] + d->alpha*d->y[k-i-1];
        psync(par);
        PFOR(i, 0, k, par) d->y[i] = d->z[i];
        if (!par || hartid() == 0) d->y[k] = d->alpha;
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
