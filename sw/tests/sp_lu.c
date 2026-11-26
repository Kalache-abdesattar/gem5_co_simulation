/*
 * sp_lu — SPLASH-2 LU, contiguous blocks (splash2x kernels/lu_cb), on NHARTS
 * harts.
 *
 * Blocked LU factorisation of an n x n matrix, each B x B block stored
 * contiguously, column-major. At step K the diagonal block's owner factors
 * it; after a barrier the owners of the blocks below it divide them by it,
 * those of the blocks right of it modify them; after another, the owners of
 * the trailing blocks update them. Blocks are dealt round the harts
 * ((I + J nblocks) mod P), so every hart reads blocks every other wrote.
 *
 * Port: the original's lu0, bdiv, bmodd, bmod, daxpy, owners and loop; its
 * InitA (lrand48, the diagonal times 10, rhs the row sums, so x = 1).
 *
 * Check: the original's (solve with the factors; every x within 1e-5 of 1),
 * and the same factorisation on hart 0 alone giving the same bits.
 *
 * Reference: S. C. Woo et al., "The SPLASH-2 programs", ISCA 1995.
 */
#include "bench.h"

#define NN      64                      /* the matrix: NN x NN */
#define BS      8                       /* the blocks: BS x BS */
#define NBLOCKS (NN / BS)
#define MAXRAND 2147483647.0

typedef struct { double a[NBLOCKS * NBLOCKS][BS * BS]; double rhs[NN]; } data_t;
static data_t P, R;

static uint64_t rand48;
static void srand48(long s) { rand48 = ((uint64_t)s << 16) | 0x330e; }
static long lrand48(void)
{
    rand48 = (0x5deece66dULL * rand48 + 0xb) & ((1ULL << 48) - 1);
    return (long)(rand48 >> 17);
}

static void daxpy(double *a, double *b, long n, double alpha) { for (long i = 0; i < n; i++) a[i] += alpha*b[i]; }

static void lu0(double *a, long n, long stride)
{
    for (long k = 0; k < n; k++)
        for (long j = k+1; j < n; j++) {
            a[k+j*stride] /= a[k+k*stride];
            double alpha = -a[k+j*stride];
            daxpy(&a[k+1+j*stride], &a[k+1+k*stride], n-k-1, alpha);
        }
}

static void bdiv(double *a, double *diag, long stride_a, long stride_diag, long dimi, long dimk)
{
    for (long k = 0; k < dimk; k++)
        for (long j = k+1; j < dimk; j++) {
            double alpha = -diag[k+j*stride_diag];
            daxpy(&a[j*stride_a], &a[k*stride_a], dimi, alpha);
        }
}

static void bmodd(double *a, double *c, long dimi, long dimj, long stride_a, long stride_c)
{
    for (long k = 0; k < dimi; k++)
        for (long j = 0; j < dimj; j++) {
            c[k+j*stride_c] /= a[k+k*stride_a];
            double alpha = -c[k+j*stride_c];
            daxpy(&c[k+1+j*stride_c], &a[k+1+k*stride_a], dimi-k-1, alpha);
        }
}

static void bmod(double *a, double *b, double *c, long dimi, long dimj, long dimk, long stridea, long strideb, long stridec)
{
    for (long k = 0; k < dimk; k++)
        for (long j = 0; j < dimj; j++) {
            double alpha = -b[k+j*strideb];
            daxpy(&c[j*stridec], &a[k*stridea], dimi, alpha);
        }
}

static long np;
static long BlockOwner(long I, long J)       { return (I + J*NBLOCKS) % np; }
static long BlockOwnerColumn(long I, long J) { (void)J; return I % np; }
static long BlockOwnerRow(long I, long J)    { (void)I; return ((J % np) + (np / 2)) % np; }

static void lu(data_t *d, long MyNum, int par)
{
    double (*a)[BS*BS] = d->a;
    for (long k = 0, K = 0; k < NN; k += BS, K++) {
        long kl = k + BS, strK = BS;
        if (BlockOwner(K, K) == MyNum) lu0(a[K+K*NBLOCKS], strK, strK);
        psync(par);
        double *D = a[K+K*NBLOCKS];
        for (long i = kl, I = K+1; i < NN; i += BS, I++)
            if (BlockOwnerColumn(I, K) == MyNum) bdiv(a[I+K*NBLOCKS], D, BS, strK, BS, strK);
        for (long j = kl, J = K+1; j < NN; j += BS, J++)
            if (BlockOwnerRow(K, J) == MyNum) bmodd(D, a[K+J*NBLOCKS], strK, BS, strK, strK);
        psync(par);
        for (long i = kl, I = K+1; i < NN; i += BS, I++) {
            double *A = a[I+K*NBLOCKS];
            for (long j = kl, J = K+1; j < NN; j += BS, J++)
                if (BlockOwner(I, J) == MyNum) bmod(A, a[K+J*NBLOCKS], a[I+J*NBLOCKS], BS, BS, strK, BS, strK, BS);
        }
    }
    psync(par);
}

// The original's InitA, for NN a multiple of BS (no edge blocks).
static void init(data_t *d)
{
    srand48(1);
    for (long j = 0; j < NN; j++)
        for (long i = 0; i < NN; i++) {
            long ii = (i/BS) + (j/BS)*NBLOCKS, jj = (i%BS)+(j%BS)*BS;
            d->a[ii][jj] = ((double)lrand48())/MAXRAND;
            if (i == j) d->a[ii][jj] *= 10;
        }
    for (long j = 0; j < NN; j++) d->rhs[j] = 0.0;
    for (long j = 0; j < NN; j++)
        for (long i = 0; i < NN; i++) d->rhs[i] += d->a[(i/BS) + (j/BS)*NBLOCKS][(i%BS)+(j%BS)*BS];
}

#define A_(d, i, j) ((d)->a[((i)/BS) + ((j)/BS)*NBLOCKS][((i)%BS)+((j)%BS)*BS])

// The original's CheckResult: L y = rhs, U x = y; x must be all ones.
static int check(data_t *d)
{
    static double y[NN];
    for (long j = 0; j < NN; j++) y[j] = d->rhs[j];
    for (long j = 0; j < NN; j++) {
        y[j] = y[j]/A_(d, j, j);
        for (long i = j+1; i < NN; i++) y[i] -= A_(d, i, j)*y[j];
    }
    for (long j = NN-1; j >= 0; j--)
        for (long i = 0; i < j; i++) y[i] -= A_(d, i, j)*y[j];
    for (long j = 0; j < NN; j++) if (bm_fabs(y[j] - 1.0) > 0.00001) return 0;
    return 1;
}

int main(void)
{
    int h = hartid();
    if (h == 0) { np = NHARTS; init(&P); }
    bsync();
    lu(&P, h, 1);
    if (h != 0) BENCH_END(1);
    int ok = check(&P);
    np = 1;
    init(&R);
    lu(&R, 0, 0);
    ok &= bench_same(P.a, R.a, sizeof P.a);
    BENCH_END(ok);
}
