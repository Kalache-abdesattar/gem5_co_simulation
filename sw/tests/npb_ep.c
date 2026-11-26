/*
 * npb_ep — NAS Parallel Benchmarks 3.4 EP (embarrassingly parallel), on
 * NHARTS harts, a smaller problem than class S.
 *
 * Pairs of uniform deviates from NPB's linear congruential generator, each
 * batch started from its own seed (found by jumping ahead), are turned into
 * Gaussian pairs by acceptance-rejection, summed, and counted in ten square
 * annuli. The batches are shared out; little is shared but the results.
 *
 * Port: NPB-CPP's OpenMP EP (hpc_workloads/src/npb/NPB-OMP/EP): randlc,
 * vranlc, the seed jump and the loop as they are, with M = 14 and MK = 10
 * (class S is M = 24, MK = 16: hours here). Each batch leaves its sums in a
 * shared row of its own; hart 0 adds the rows in batch order, so the result
 * does not depend on the number of harts. log and sqrt are bmath.h's.
 *
 * Check: class S's verification values do not apply to this size, so: the
 * same batches on hart 0 alone give the same bits, and the pairs accepted
 * are pi/4 of all, within 2%.
 *
 * Reference: D. Bailey et al., "The NAS Parallel Benchmarks", RNR-91-002.
 */
#include "bench.h"

#define M       14
#define MK      10
#define MM      (M - MK)
#define NN      (1 << MM)
#define NK      (1 << MK)
#define NQ      10
#define A       1220703125.0
#define S       271828183.0

typedef struct { double sx[NN], sy[NN], q[NN][NQ]; } data_t;
static data_t P, R;
static double xbuf[NHARTS][2 * NK];
static double an;

static const double r23 = 1.1920928955078125e-07, r46 = r23 * r23, t23 = 8.388608e+06, t46 = t23 * t23;

static double randlc(double *x, double a)
{
    double t1, t2, t3, t4, a1, a2, x1, x2, z;
    t1 = r23 * a; a1 = (int)t1; a2 = a - t23 * a1;
    t1 = r23 * (*x); x1 = (int)t1; x2 = (*x) - t23 * x1;
    t1 = a1 * x2 + a2 * x1; t2 = (int)(r23 * t1); z = t1 - t23 * t2;
    t3 = t23 * z + a2 * x2; t4 = (int)(r46 * t3);
    (*x) = t3 - t46 * t4;
    return r46 * (*x);
}

static void vranlc(int n, double *x_seed, double a, double y[])
{
    double x, t1, t2, t3, t4, a1, a2, x1, x2, z;
    t1 = r23 * a; a1 = (int)t1; a2 = a - t23 * a1;
    x = *x_seed;
    for (int i = 0; i < n; i++) {
        t1 = r23 * x; x1 = (int)t1; x2 = x - t23 * x1;
        t1 = a1 * x2 + a2 * x1; t2 = (int)(r23 * t1); z = t1 - t23 * t2;
        t3 = t23 * z + a2 * x2; t4 = (int)(r46 * t3);
        x = t3 - t46 * t4;
        y[i] = r46 * x;
    }
    *x_seed = x;
}

static void batches(data_t *d, int par)
{
    double *x = xbuf[par ? hartid() : 0];
    int k_offset = -1;
    PFOR(k0, 0, NN, par) {
        int k = k0 + 1, kk = k_offset + k;
        double t1 = S, t2 = an, t3, t4;
        for (int i = 1; i <= 100; i++) {
            int ik = kk / 2;
            if ((2*ik) != kk) t3 = randlc(&t1, t2);
            if (ik == 0) break;
            t3 = randlc(&t2, t2);
            kk = ik;
        }
        (void)t3;
        vranlc(2*NK, &t1, A, x);
        double sx = 0.0, sy = 0.0, qq[NQ] = {0};
        for (int i = 0; i < NK; i++) {
            double x1 = 2.0 * x[2*i] - 1.0, x2 = 2.0 * x[2*i+1] - 1.0;
            t1 = x1 * x1 + x2 * x2;
            if (t1 <= 1.0) {
                t2 = bm_sqrt(-2.0 * bm_log(t1) / t1);
                t3 = (x1 * t2);
                t4 = (x2 * t2);
                int l = (int)(bm_fabs(t3) > bm_fabs(t4) ? bm_fabs(t3) : bm_fabs(t4));
                qq[l] += 1.0;
                sx = sx + t3;
                sy = sy + t4;
            }
        }
        d->sx[k0] = sx;
        d->sy[k0] = sy;
        for (int i = 0; i < NQ; i++) d->q[k0][i] = qq[i];
    }
}

int main(void)
{
    if (hartid() == 0) {
        double t1 = A;
        for (int i = 0; i < MK+1; i++) (void)randlc(&t1, t1);   /* an = A^(2 NK) mod 2^46 */
        an = t1;
    }
    bsync();
    batches(&P, 1);
    bsync();
    if (hartid() != 0) BENCH_END(1);
    batches(&R, 0);
    double gc = 0.0, sx = 0.0, sy = 0.0;
    for (int k = 0; k < NN; k++) {
        sx += P.sx[k]; sy += P.sy[k];
        for (int i = 0; i < NQ; i++) gc += P.q[k][i];
    }
    double want = (double)NN * NK * BM_PI / 4;
    int ok = bench_same(&P, &R, sizeof P) && bm_fabs(gc - want) < 0.02 * want && sx != 0.0 && sy != 0.0;
    BENCH_END(ok);
}
