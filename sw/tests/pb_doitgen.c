/*
 * pb_doitgen — PolyBench/C 4.2.1 doitgen, MINI dataset, on NHARTS harts.
 *
 * multiresolution analysis kernel: A[r][q][*] := A[r][q][*] C4.
 * Parallel: r; each hart its own sum vector.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define NQ 8
#define NR 10
#define NP 12
typedef struct { double A[NR][NQ][NP], C4[NP][NP]; } data_t;
static data_t P, R;
static double sum[NHARTS][NP];

static void init(data_t *d)
{
    for (int i = 0; i < NR; i++) for (int j = 0; j < NQ; j++) for (int k = 0; k < NP; k++)
        d->A[i][j][k] = (double)((i*j + k)%NP) / NP;
    for (int i = 0; i < NP; i++) for (int j = 0; j < NP; j++) d->C4[i][j] = (double)(i*j % NP) / NP;
}

static void kernel(data_t *d, int par)
{
    double *s = sum[hartid()];
    PFOR(r, 0, NR, par)
        for (int q = 0; q < NQ; q++) {
            for (int p = 0; p < NP; p++) {
                s[p] = 0.0;
                for (int k = 0; k < NP; k++) s[p] += d->A[r][q][k] * d->C4[k][p];
            }
            for (int p = 0; p < NP; p++) d->A[r][q][p] = s[p];
        }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
