// bmath.h — the few libm functions the bare-metal benchmarks need.
//
// The toolchain's newlib libm is built for the medlow code model only, so it
// cannot be linked at 0x80000000; these stand in for it. Double precision,
// a few ulp, no errno, no special cases beyond what the benchmarks reach.
// Every benchmark checks itself against a reference computed with the same
// functions, so they need to be accurate, not identical to libm.
#pragma once
#include <stdint.h>

#define BM_PI     3.14159265358979323846
#define BM_LN2    0.69314718055994530942

static inline double bm_sqrt(double x) { double r; __asm__("fsqrt.d %0, %1" : "=f"(r) : "f"(x)); return r; }
static inline double bm_fabs(double x) { return x < 0 ? -x : x; }

static inline double bm_floor(double x)
{
    if (x >= 9.0e15 || x <= -9.0e15) return x;
    int64_t i = (int64_t)x;
    double d = (double)i;
    return (d > x) ? d - 1.0 : d;
}

static inline double bm_ldexp(double x, int e)
{
    union { double d; uint64_t u; } s;
    s.u = (uint64_t)(e + 1023) << 52;
    return x * s.d;
}

// exp: x = k ln2 + r, |r| <= ln2/2; e^r by its Taylor series to r^13.
static inline double bm_exp(double x)
{
    if (x > 709.0) x = 709.0;
    if (x < -708.0) return 0.0;
    double kf = bm_floor(x / BM_LN2 + 0.5);
    double r = x - kf * BM_LN2;
    double t = 1.0, s = 1.0;
    for (int n = 1; n <= 13; n++) { t *= r / n; s += t; }
    return bm_ldexp(s, (int)kf);
}

// log: x = m 2^e, m in [sqrt(1/2), sqrt(2)); log m = 2 atanh((m-1)/(m+1)).
static inline double bm_log(double x)
{
    union { double d; uint64_t u; } v = { x };
    int e = (int)((v.u >> 52) & 0x7ff) - 1023;
    v.u = (v.u & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL;
    double m = v.d;
    if (m > 1.41421356237309504880) { m *= 0.5; e++; }
    double z = (m - 1.0) / (m + 1.0), z2 = z * z, t = z, s = 0.0;
    for (int n = 1; n <= 41; n += 2) { s += t / n; t *= z2; }
    return 2.0 * s + e * BM_LN2;
}

static inline double bm_pow(double x, double y) { return bm_exp(y * bm_log(x)); }

// sin and cos: reduced to [-pi/4, pi/4] by quadrant, then Taylor series.
static inline double bm_sin_k(double r) { double r2 = r * r, t = r, s = r; for (int n = 3; n <= 23; n += 2) { t *= -r2 / ((n - 1) * n); s += t; } return s; }
static inline double bm_cos_k(double r) { double r2 = r * r, t = 1.0, s = 1.0; for (int n = 2; n <= 22; n += 2) { t *= -r2 / ((n - 1) * n); s += t; } return s; }
static inline void bm_sincos(double x, double *sn, double *cs)
{
    double q = bm_floor(x / (BM_PI / 2) + 0.5);
    double r = x - q * (BM_PI / 2);
    int k = (int)((int64_t)q & 3);
    double s = bm_sin_k(r), c = bm_cos_k(r);
    switch (k) {
        case 0:  *sn =  s; *cs =  c; break;
        case 1:  *sn =  c; *cs = -s; break;
        case 2:  *sn = -s; *cs = -c; break;
        default: *sn = -c; *cs =  s; break;
    }
}
static inline double bm_sin(double x) { double s, c; bm_sincos(x, &s, &c); return s; }
static inline double bm_cos(double x) { double s, c; bm_sincos(x, &s, &c); return c; }

// Relative-or-absolute closeness, for results computed in another order.
static inline int bm_close(double a, double b, double tol)
{
    double d = bm_fabs(a - b), m = bm_fabs(a) > bm_fabs(b) ? bm_fabs(a) : bm_fabs(b);
    return d <= tol || d <= tol * m;
}
