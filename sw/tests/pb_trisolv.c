/*
 * pb_trisolv — PolyBench/C 4.2.1 trisolv, MINI dataset, on NHARTS harts.
 *
 * forward substitution, L x = b.
 * Parallel: by column: hart 0 finishes x[j], then each hart subtracts its rows' L[i][j] x[j]. Each x[i] sees PolyBench's operations in its order.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 40
typedef struct { double L[N][N], x[N], b[N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) {
        d->x[i] = -999;
        d->b[i] = i;
        for (int j = 0; j <= i; j++) d->L[i][j] = (double)(i+N-j+1)*2/N;
    }
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, N, par) d->x[i] = d->b[i];
    psync(par);
    for (int j = 0; j < N; j++) {
        if (!par || hartid() == 0) d->x[j] = d->x[j] / d->L[j][j];
        psync(par);
        PFOR(i, j + 1, N, par) d->x[i] -= d->L[i][j] * d->x[j];
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
