/*
 * pb_2mm — PolyBench/C 4.2.1 2mm, MINI dataset, on NHARTS harts.
 *
 * D := alpha*A*B*C + beta*D.
 * Parallel: rows of tmp, then rows of D.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define NI 16
#define NJ 18
#define NK 22
#define NL 24
typedef struct { double alpha, beta, tmp[NI][NJ], A[NI][NK], B[NK][NJ], C[NJ][NL], D[NI][NL]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    d->alpha = 1.5; d->beta = 1.2;
    for (int i = 0; i < NI; i++) for (int j = 0; j < NK; j++) d->A[i][j] = (double)((i*j+1) % NI) / NI;
    for (int i = 0; i < NK; i++) for (int j = 0; j < NJ; j++) d->B[i][j] = (double)(i*(j+1) % NJ) / NJ;
    for (int i = 0; i < NJ; i++) for (int j = 0; j < NL; j++) d->C[i][j] = (double)((i*(j+3)+1) % NL) / NL;
    for (int i = 0; i < NI; i++) for (int j = 0; j < NL; j++) d->D[i][j] = (double)(i*(j+2) % NK) / NK;
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, NI, par)
        for (int j = 0; j < NJ; j++) {
            d->tmp[i][j] = 0.0;
            for (int k = 0; k < NK; ++k) d->tmp[i][j] += d->alpha * d->A[i][k] * d->B[k][j];
        }
    psync(par);
    PFOR(i, 0, NI, par)
        for (int j = 0; j < NL; j++) {
            d->D[i][j] *= d->beta;
            for (int k = 0; k < NJ; ++k) d->D[i][j] += d->tmp[i][k] * d->C[k][j];
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
