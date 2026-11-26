/*
 * sp_fft — SPLASH-2 FFT (splash2x kernels/fft), on NHARTS harts.
 *
 * The six-step 1-D FFT of N = 2^M complex points as a rootN x rootN matrix:
 * transpose, rootN FFTs on rows, twiddle, transpose, FFTs, transpose. Each
 * hart owns rootN/NHARTS rows of every matrix; the blocked transposes read
 * the other harts' rows, so every step moves the data between all caches.
 * Forward, then inverse (the original's -t), as the original.
 *
 * Port: the original's code, with SPLASH's macros for the barrier, drand48
 * for the input, no page padding (no pages here: pad_length is a line).
 *
 * Check: the original's (the checksum after the inverse equals the one
 * before), every point back to its input, and the same run on hart 0 alone
 * giving the same bits.
 *
 * Reference: S. C. Woo et al., "The SPLASH-2 programs", ISCA 1995.
 */
#include "bench.h"

#define M        10                      /* 2^M points */
#define N        (1 << M)
#define ROOTN    (1 << (M / 2))
#define PAD      4                       /* a 64-byte line of complex doubles */
#define NUM_CACHE_LINES 65536
#define XSIZE    (2 * (N + ROOTN * PAD))

typedef struct {
    double x[XSIZE], trans[XSIZE], umain2[XSIZE], umain[2 * ROOTN];
} data_t;
static data_t P, R;
static double x0[XSIZE];
static double upriv[NHARTS][2 * ROOTN];

static uint64_t rand48;
static void srand48(long s) { rand48 = ((uint64_t)s << 16) | 0x330e; }
static double drand48(void)
{
    rand48 = (0x5deece66dULL * rand48 + 0xb) & ((1ULL << 48) - 1);
    return (double)rand48 / (double)(1ULL << 48);
}

static void InitX(double *x)
{
    srand48(0);
    for (long j = 0; j < ROOTN; j++) {
        long k = j * (ROOTN + PAD);
        for (long i = 0; i < ROOTN; i++) { x[2*(k+i)] = drand48(); x[2*(k+i)+1] = drand48(); }
    }
}

static void InitU(long n, double *u)
{
    for (long q = 0; 1 << q < n; q++) {
        long n1 = 1 << q, base = n1 - 1;
        for (long j = 0; j < n1; j++) {
            if (base + j > ROOTN - 1) return;
            u[2*(base+j)] = bm_cos(2.0*BM_PI*j/(2*n1));
            u[2*(base+j)+1] = -bm_sin(2.0*BM_PI*j/(2*n1));
        }
    }
}

static void InitU2(long n, double *u, long n1)
{
    for (long j = 0; j < n1; j++) {
        long k = j*(ROOTN+PAD);
        for (long i = 0; i < n1; i++) {
            u[2*(k+i)] = bm_cos(2.0*BM_PI*i*j/(n));
            u[2*(k+i)+1] = -bm_sin(2.0*BM_PI*i*j/(n));
        }
    }
}

static double CheckSum(double *x)
{
    double cks = 0.0;
    for (long j = 0; j < ROOTN; j++) {
        long k = j * (ROOTN + PAD);
        for (long i = 0; i < ROOTN; i++) cks += x[2*(k+i)] + x[2*(k+i)+1];
    }
    return cks;
}

static long BitReverse(long m, long k)
{
    long j = 0, tmp = k;
    for (long i = 0; i < m; i++) { j = 2*j + (tmp&0x1); tmp = tmp>>1; }
    return j;
}

static void Reverse(long n, long m, double *x)
{
    for (long k = 0; k < n; k++) {
        long j = BitReverse(m, k);
        if (j > k) {
            double t;
            t = x[2*j];   x[2*j] = x[2*k];     x[2*k] = t;
            t = x[2*j+1]; x[2*j+1] = x[2*k+1]; x[2*k+1] = t;
        }
    }
}

static void FFT1DOnce(long direction, long m, long n, double *u, double *x)
{
    Reverse(n, m, x);
    for (long q = 1; q <= m; q++) {
        long L = 1<<q, r = n/L, Lstar = L/2;
        double *u1 = &u[2*(Lstar-1)];
        for (long k = 0; k < r; k++) {
            double *x1 = &x[2*(k*L)], *x2 = &x[2*(k*L+Lstar)];
            for (long j = 0; j < Lstar; j++) {
                double omega_r = u1[2*j], omega_c = direction*u1[2*j+1];
                double x_r = x2[2*j], x_c = x2[2*j+1];
                double tau_r = omega_r*x_r - omega_c*x_c, tau_c = omega_r*x_c + omega_c*x_r;
                x_r = x1[2*j]; x_c = x1[2*j+1];
                x2[2*j] = x_r - tau_r; x2[2*j+1] = x_c - tau_c;
                x1[2*j] = x_r + tau_r; x1[2*j+1] = x_c + tau_c;
            }
        }
    }
}

static void TwiddleOneCol(long direction, long n1, long j, double *u, double *x)
{
    for (long i = 0; i < n1; i++) {
        double omega_r = u[2*(j*(n1+PAD)+i)], omega_c = direction*u[2*(j*(n1+PAD)+i)+1];
        double x_r = x[2*i], x_c = x[2*i+1];
        x[2*i] = omega_r*x_r - omega_c*x_c;
        x[2*i+1] = omega_r*x_c + omega_c*x_r;
    }
}

static void Scale(long n1, long n, double *x)
{
    for (long i = 0; i < n1; i++) { x[2*i] /= n; x[2*i+1] /= n; }
}

// The original's blocked transpose: each hart its own rows of dest, block by
// block from each other hart's rows of src, the next hart's first.
static void Transpose(long n1, double *src, double *dest, long MyNum, long MyFirst, long MyLast, long np)
{
    long blksize = MyLast-MyFirst;
    long numblks = (2*blksize)/NUM_CACHE_LINES;
    if (numblks * NUM_CACHE_LINES != 2 * blksize) numblks++;
    blksize = blksize / numblks;
    long row_count = n1/np, n1p = n1+PAD;
    for (long pass = 0; pass < 3; pass++) {
        long lo = pass == 0 ? MyNum + 1 : pass == 1 ? 0 : MyNum;
        long hi = pass == 0 ? np : pass == 1 ? MyNum : MyNum + 1;
        for (long l = lo; l < hi; l++) {
            long v_off = l*row_count;
            for (long k = 0; k < numblks; k++) {
                long h_off = MyFirst;
                for (long m = 0; m < numblks; m++) {
                    for (long i = 0; i < blksize; i++) {
                        long v = v_off + i;
                        for (long j = 0; j < blksize; j++) {
                            long h = h_off + j;
                            dest[2*(h*n1p+v)] = src[2*(v*n1p+h)];
                            dest[2*(h*n1p+v)+1] = src[2*(v*n1p+h)+1];
                        }
                    }
                    h_off += blksize;
                }
                v_off += blksize;
            }
        }
    }
}

static void FFT1D(long direction, double *x, double *scratch, double *up, double *umain2,
                  long MyNum, long MyFirst, long MyLast, long np, int par)
{
    long m1 = M/2, n1 = 1<<m1;
    psync(par);
    Transpose(n1, x, scratch, MyNum, MyFirst, MyLast, np);
    for (long j = MyFirst; j < MyLast; j++) {
        FFT1DOnce(direction, m1, n1, up, &scratch[2*j*(n1+PAD)]);
        TwiddleOneCol(direction, n1, j, umain2, &scratch[2*j*(n1+PAD)]);
    }
    psync(par);
    Transpose(n1, scratch, x, MyNum, MyFirst, MyLast, np);
    for (long j = MyFirst; j < MyLast; j++) {
        FFT1DOnce(direction, m1, n1, up, &x[2*j*(n1+PAD)]);
        if (direction == -1) Scale(n1, N, &x[2*j*(n1+PAD)]);
    }
    psync(par);
    Transpose(n1, x, scratch, MyNum, MyFirst, MyLast, np);
    psync(par);
    for (long j = MyFirst; j < MyLast; j++)                 /* CopyColumn */
        for (long i = 0; i < n1; i++) {
            x[2*j*(n1+PAD)+2*i] = scratch[2*j*(n1+PAD)+2*i];
            x[2*j*(n1+PAD)+2*i+1] = scratch[2*j*(n1+PAD)+2*i+1];
        }
    psync(par);
}

static void init(data_t *d)
{
    InitX(d->x);
    InitU(N, d->umain);
    InitU2(N, d->umain2, ROOTN);
}

static void kernel(data_t *d, int par)
{
    long np = par ? NHARTS : 1, me = par ? hartid() : 0;
    long MyFirst = ROOTN*me/np, MyLast = ROOTN*(me+1)/np;
    double *up = upriv[me];
    for (long i = 0; i < 2*(ROOTN-1); i++) up[i] = d->umain[i];
    FFT1D(1, d->x, d->trans, up, d->umain2, me, MyFirst, MyLast, np, par);
    FFT1D(-1, d->x, d->trans, up, d->umain2, me, MyFirst, MyLast, np, par);
}

int main(void)
{
    int h = hartid();
    if (h == 0) { init(&P); InitX(x0); }
    bsync();
    kernel(&P, 1);
    bsync();
    if (h != 0) BENCH_END(1);
    double ck1 = CheckSum(x0), ck3 = CheckSum(P.x);
    int ok = bm_close(ck1, ck3, 1e-9);
    for (long i = 0; i < XSIZE; i++) ok &= bm_close(P.x[i], x0[i], 1e-9);
    init(&R);
    kernel(&R, 0);
    ok &= bench_same(P.x, R.x, sizeof P.x);
    BENCH_END(ok);
}
