/*
 * pb_fdtd2d — PolyBench/C 4.2.1 fdtd2d, MINI dataset, on NHARTS harts.
 *
 * 2-D finite-difference time-domain kernel, TMAX steps.
 * Parallel: rows of ey and ex, then rows of hz; barriers between.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define TMAX 20
#define NX 20
#define NY 30
typedef struct { double ex[NX][NY], ey[NX][NY], hz[NX][NY], fict[TMAX]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < TMAX; i++) d->fict[i] = (double)i;
    for (int i = 0; i < NX; i++)
        for (int j = 0; j < NY; j++) {
            d->ex[i][j] = ((double)i*(j+1)) / NX;
            d->ey[i][j] = ((double)i*(j+2)) / NY;
            d->hz[i][j] = ((double)i*(j+3)) / NX;
        }
}

static void kernel(data_t *d, int par)
{
    for (int t = 0; t < TMAX; t++) {
        PFOR(i, 0, NX, par) {
            if (i == 0) for (int j = 0; j < NY; j++) d->ey[0][j] = d->fict[t];
            else for (int j = 0; j < NY; j++) d->ey[i][j] = d->ey[i][j] - 0.5*(d->hz[i][j]-d->hz[i-1][j]);
            for (int j = 1; j < NY; j++) d->ex[i][j] = d->ex[i][j] - 0.5*(d->hz[i][j]-d->hz[i][j-1]);
        }
        psync(par);
        PFOR(i, 0, NX - 1, par)
            for (int j = 0; j < NY - 1; j++)
                d->hz[i][j] = d->hz[i][j] - 0.7*(d->ex[i][j+1] - d->ex[i][j] + d->ey[i+1][j] - d->ey[i][j]);
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
