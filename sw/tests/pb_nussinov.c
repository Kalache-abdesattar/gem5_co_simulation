/*
 * pb_nussinov — PolyBench/C 4.2.1 nussinov, MINI dataset, on NHARTS harts.
 *
 * RNA folding by dynamic programming.
 * Parallel: by anti-diagonal d = j - i, each hart a share of the cells, a barrier after each; each cell's operations in PolyBench's order.
 * Check: the same kernel again on hart 0 alone; every output bit equal.
 *
 * Reference: L.-N. Pouchet, PolyBench/C 4.2.1 (hpc_workloads/src/polybench).
 */
#include "bench.h"

#define N 60
typedef struct { int seq[N]; int table[N][N]; } data_t;
static data_t P, R;

#define match(b1, b2) (((b1)+(b2)) == 3 ? 1 : 0)
#define max_score(s1, s2) ((s1 >= s2) ? s1 : s2)

static void init(data_t *d)
{
    for (int i = 0; i < N; i++) d->seq[i] = (i+1)%4;
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) d->table[i][j] = 0;
}

static void kernel(data_t *d, int par)
{
    for (int dd = 1; dd < N; dd++) {
        PFOR(i, 0, N - dd, par) {
            int j = i + dd;
            if (j-1 >= 0) d->table[i][j] = max_score(d->table[i][j], d->table[i][j-1]);
            if (i+1 < N) d->table[i][j] = max_score(d->table[i][j], d->table[i+1][j]);
            if (j-1 >= 0 && i+1 < N) {
                if (i < j-1) d->table[i][j] = max_score(d->table[i][j], d->table[i+1][j-1]+match(d->seq[i], d->seq[j]));
                else d->table[i][j] = max_score(d->table[i][j], d->table[i+1][j-1]);
            }
            for (int k = i+1; k < j; k++) d->table[i][j] = max_score(d->table[i][j], d->table[i][k] + d->table[k+1][j]);
        }
        psync(par);
    }
}

int main(void)
{
    BENCH_PAR_VS_SEQ(data_t, P, R, init, kernel);
}
