/*
 * pb_3mm — PolyBench/C 4.2.1 3mm, MINI dataset, on NHARTS harts.
 *
 * G := (A*B)*(C*D).
 * Parallel: rows of E and F, then rows of G.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define NI 16
#define NJ 18
#define NK 20
#define NL 22
#define NM 24
typedef struct { double E[NI][NJ], A[NI][NK], B[NK][NJ], F[NJ][NL], C[NJ][NM], D[NM][NL], G[NI][NL]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < NI; i++) for (int j = 0; j < NK; j++) d->A[i][j] = (double)((i*j+1) % NI) / (5*NI);
    for (int i = 0; i < NK; i++) for (int j = 0; j < NJ; j++) d->B[i][j] = (double)((i*(j+1)+2) % NJ) / (5*NJ);
    for (int i = 0; i < NJ; i++) for (int j = 0; j < NM; j++) d->C[i][j] = (double)(i*(j+3) % NL) / (5*NL);
    for (int i = 0; i < NM; i++) for (int j = 0; j < NL; j++) d->D[i][j] = (double)((i*(j+2)+2) % NK) / (5*NK);
}

static void kernel(data_t *d, int par)
{
    PFOR(i, 0, NI, par)
        for (int j = 0; j < NJ; j++) {
            d->E[i][j] = 0.0;
            for (int k = 0; k < NK; ++k) d->E[i][j] += d->A[i][k] * d->B[k][j];
        }
    PFOR(i, 0, NJ, par)
        for (int j = 0; j < NL; j++) {
            d->F[i][j] = 0.0;
            for (int k = 0; k < NM; ++k) d->F[i][j] += d->C[i][k] * d->D[k][j];
        }
    psync(par);
    PFOR(i, 0, NI, par)
        for (int j = 0; j < NL; j++) {
            d->G[i][j] = 0.0;
            for (int k = 0; k < NJ; ++k) d->G[i][j] += d->E[i][k] * d->F[k][j];
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
