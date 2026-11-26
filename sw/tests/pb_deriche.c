/*
 * pb_deriche — PolyBench/C 4.2.1 deriche, MINI dataset, on NHARTS harts.
 *
 * Deriche edge-detection filter, forward and backward passes by row, then by column.
 * Parallel: rows for the horizontal passes, columns for the vertical ones (every hart in every line).
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define W 64
#define H 64
typedef struct { double alpha, imgIn[W][H], imgOut[W][H], y1[W][H], y2[W][H]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 0.25;
    for (int i = 0; i < W; i++) for (int j = 0; j < H; j++) d->imgIn[i][j] = (double)((313*i+991*j)%65536) / 65535.0f;
}

static void kernel(data_t *d, int par)
{
    double alpha = d->alpha;
    double k = (1.0-bm_exp(-alpha))*(1.0-bm_exp(-alpha))/(1.0+2.0*alpha*bm_exp(-alpha)-bm_exp(2.0*alpha));
    double a1, a2, a3, a4, a5, a6, a7, a8, b1, b2, c1, c2;
    a1 = a5 = k;
    a2 = a6 = k*bm_exp(-alpha)*(alpha-1.0);
    a3 = a7 = k*bm_exp(-alpha)*(alpha+1.0);
    a4 = a8 = -k*bm_exp(-2.0*alpha);
    b1 = bm_pow(2.0, -alpha);
    b2 = -bm_exp(-2.0*alpha);
    c1 = c2 = 1;
    PFOR(i, 0, W, par) {
        double ym1 = 0.0, ym2 = 0.0, xm1 = 0.0;
        for (int j = 0; j < H; j++) {
            d->y1[i][j] = a1*d->imgIn[i][j] + a2*xm1 + b1*ym1 + b2*ym2;
            xm1 = d->imgIn[i][j]; ym2 = ym1; ym1 = d->y1[i][j];
        }
        double yp1 = 0.0, yp2 = 0.0, xp1 = 0.0, xp2 = 0.0;
        for (int j = H-1; j >= 0; j--) {
            d->y2[i][j] = a3*xp1 + a4*xp2 + b1*yp1 + b2*yp2;
            xp2 = xp1; xp1 = d->imgIn[i][j]; yp2 = yp1; yp1 = d->y2[i][j];
        }
        for (int j = 0; j < H; j++) d->imgOut[i][j] = c1 * (d->y1[i][j] + d->y2[i][j]);
    }
    psync(par);
    PFOR(j, 0, H, par) {
        double tm1 = 0.0, ym1 = 0.0, ym2 = 0.0;
        for (int i = 0; i < W; i++) {
            d->y1[i][j] = a5*d->imgOut[i][j] + a6*tm1 + b1*ym1 + b2*ym2;
            tm1 = d->imgOut[i][j]; ym2 = ym1; ym1 = d->y1[i][j];
        }
        double tp1 = 0.0, tp2 = 0.0, yp1 = 0.0, yp2 = 0.0;
        for (int i = W-1; i >= 0; i--) {
            d->y2[i][j] = a7*tp1 + a8*tp2 + b1*yp1 + b2*yp2;
            tp2 = tp1; tp1 = d->imgOut[i][j]; yp2 = yp1; yp1 = d->y2[i][j];
        }
    }
    psync(par);
    PFOR(i, 0, W, par) for (int j = 0; j < H; j++) d->imgOut[i][j] = c2*(d->y1[i][j] + d->y2[i][j]);
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
