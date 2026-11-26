/*
 * pb_floydwarshall — PolyBench/C 4.2.1 floydwarshall, MINI dataset, on NHARTS harts.
 *
 * all-pairs shortest paths.
 * Parallel: rows, a barrier after each k.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 60
typedef struct { int path[N][N]; } data_t;
static data_t P, R;

static void init(data_t *d)
{
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) {
            d->path[i][j] = i*j%7+1;
            if ((i+j)%13 == 0 || (i+j)%7==0 || (i+j)%11 == 0) d->path[i][j] = 999;
        }
}

static void kernel(data_t *d, int par)
{
    for (int k = 0; k < N; k++) {
        PFOR(i, 0, N, par)
            for (int j = 0; j < N; j++)
                d->path[i][j] = d->path[i][j] < d->path[i][k] + d->path[k][j] ? d->path[i][j] : d->path[i][k] + d->path[k][j];
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
