/*
 * pb_adi — PolyBench/C 4.2.1 adi, MINI dataset, on NHARTS harts.
 *
 * alternating-direction implicit solver, TSTEPS steps.
 * Parallel: the column sweep by column (v written down columns: every hart in every line), then the row sweep by row.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define TSTEPS 20
#define N 20
typedef struct { double u[N][N], v[N][N], p[N][N], q[N][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) d->u[i][j] = (double)(i + N-j) / N;
}

static void kernel(data_t *d, int par)
{
    double DX = 1.0/(double)N, DY = 1.0/(double)N, DT = 1.0/(double)TSTEPS, B1 = 2.0, B2 = 1.0;
    double mul1 = B1 * DT / (DX * DX), mul2 = B2 * DT / (DY * DY);
    double a = -mul1 / 2.0, b = 1.0+mul1, c = a, dd = -mul2 / 2.0, e = 1.0+mul2, f = dd;
    for (int t = 1; t <= TSTEPS; t++) {
        PFOR(i, 1, N - 1, par) {
            d->v[0][i] = 1.0;
            d->p[i][0] = 0.0;
            d->q[i][0] = d->v[0][i];
            for (int j = 1; j < N-1; j++) {
                d->p[i][j] = -c / (a*d->p[i][j-1]+b);
                d->q[i][j] = (-dd*d->u[j][i-1]+(1.0+2.0*dd)*d->u[j][i] - f*d->u[j][i+1]-a*d->q[i][j-1])/(a*d->p[i][j-1]+b);
            }
            d->v[N-1][i] = 1.0;
            for (int j = N-2; j >= 1; j--) d->v[j][i] = d->p[i][j] * d->v[j+1][i] + d->q[i][j];
        }
        psync(par);
        PFOR(i, 1, N - 1, par) {
            d->u[i][0] = 1.0;
            d->p[i][0] = 0.0;
            d->q[i][0] = d->u[i][0];
            for (int j = 1; j < N-1; j++) {
                d->p[i][j] = -f / (dd*d->p[i][j-1]+e);
                d->q[i][j] = (-a*d->v[i-1][j]+(1.0+2.0*a)*d->v[i][j] - c*d->v[i+1][j]-dd*d->q[i][j-1])/(dd*d->p[i][j-1]+e);
            }
            d->u[i][N-1] = 1.0;
            for (int j = N-2; j >= 1; j--) d->u[i][j] = d->p[i][j] * d->u[i][j+1] + d->q[i][j];
        }
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
