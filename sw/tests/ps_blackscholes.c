/*
 * ps_blackscholes — PARSEC 3.0 blackscholes, on NHARTS harts.
 *
 * European option prices by the Black-Scholes formula. Hart 0 lays the
 * options out as arrays, as the original's main does; each hart prices a
 * contiguous share, NUM_RUNS times, into one shared array of prices.
 *
 * Port: the original's CNDF, BlkSchlsEqEuroNoDiv and bs_thread (pthreads
 * version), fptype float, as in PARSEC; exp, log and sqrt are bmath.h's.
 * The input is optionData.txt itself (ps_blackscholes_data.inc), 1,000
 * options with DerivaGem's reference prices; two runs, not 100.
 *
 * Check: the original's (ERR_CHK): every price within 1e-4 of DerivaGem's;
 * and the same on hart 0 alone giving the same bits.
 *
 * Reference: C. Bienia et al., "The PARSEC benchmark suite", PACT 2008.
 */
#include "bench.h"

#define fptype float
#define NUM_RUNS 2
#define inv_sqrt_2xPI 0.39894228040143270286

typedef struct {
    fptype s, strike, r, divq, v, t;
    const char *OptionType;
    fptype divs, DGrefval;
} OptionData;

static const OptionData data[] = {
#include "ps_blackscholes_data.inc"
};
#define numOptions ((int)(sizeof data / sizeof data[0]))

static fptype sptprice[numOptions], strike[numOptions], rate[numOptions], volatility[numOptions], otime[numOptions];
static int otype[numOptions];
static fptype prices[numOptions], prices_seq[numOptions];

static fptype CNDF(fptype InputX)
{
    int sign;
    fptype OutputX, xInput, xNPrimeofX, expValues, xK2, xK2_2, xK2_3, xK2_4, xK2_5, xLocal, xLocal_1, xLocal_2, xLocal_3;
    if (InputX < 0.0) { InputX = -InputX; sign = 1; } else sign = 0;
    xInput = InputX;
    expValues = bm_exp(-0.5f * InputX * InputX);
    xNPrimeofX = expValues;
    xNPrimeofX = xNPrimeofX * inv_sqrt_2xPI;
    xK2 = 0.2316419 * xInput;
    xK2 = 1.0 + xK2;
    xK2 = 1.0 / xK2;
    xK2_2 = xK2 * xK2;
    xK2_3 = xK2_2 * xK2;
    xK2_4 = xK2_3 * xK2;
    xK2_5 = xK2_4 * xK2;
    xLocal_1 = xK2 * 0.319381530;
    xLocal_2 = xK2_2 * (-0.356563782);
    xLocal_3 = xK2_3 * 1.781477937;
    xLocal_2 = xLocal_2 + xLocal_3;
    xLocal_3 = xK2_4 * (-1.821255978);
    xLocal_2 = xLocal_2 + xLocal_3;
    xLocal_3 = xK2_5 * 1.330274429;
    xLocal_2 = xLocal_2 + xLocal_3;
    xLocal_1 = xLocal_2 + xLocal_1;
    xLocal = xLocal_1 * xNPrimeofX;
    xLocal = 1.0 - xLocal;
    OutputX = xLocal;
    if (sign) OutputX = 1.0 - OutputX;
    return OutputX;
}

static fptype BlkSchlsEqEuroNoDiv(fptype sptprice, fptype strike, fptype rate, fptype volatility,
                                  fptype time, int otype, float timet)
{
    (void)timet;
    fptype OptionPrice, xSqrtTime, logValues, xLogTerm, xD1, xD2, xPowerTerm, xDen, d1, d2;
    fptype FutureValueX, NofXd1, NofXd2, NegNofXd1, NegNofXd2;
    xSqrtTime = bm_sqrt(time);
    logValues = bm_log(sptprice / strike);
    xLogTerm = logValues;
    xPowerTerm = volatility * volatility;
    xPowerTerm = xPowerTerm * 0.5;
    xD1 = rate + xPowerTerm;
    xD1 = xD1 * time;
    xD1 = xD1 + xLogTerm;
    xDen = volatility * xSqrtTime;
    xD1 = xD1 / xDen;
    xD2 = xD1 - xDen;
    d1 = xD1;
    d2 = xD2;
    NofXd1 = CNDF(d1);
    NofXd2 = CNDF(d2);
    FutureValueX = strike * (bm_exp(-(rate)*(time)));
    if (otype == 0) {
        OptionPrice = (sptprice * NofXd1) - (FutureValueX * NofXd2);
    } else {
        NegNofXd1 = (1.0 - NofXd1);
        NegNofXd2 = (1.0 - NofXd2);
        OptionPrice = (FutureValueX * NegNofXd2) - (sptprice * NegNofXd1);
    }
    return OptionPrice;
}

static void bs_thread(int tid, int nThreads, fptype *out)
{
    int start = tid * (numOptions / nThreads), end = start + (numOptions / nThreads);
    if (tid == nThreads - 1) end = numOptions;        /* the original needs nThreads to divide it */
    for (int j = 0; j < NUM_RUNS; j++)
        for (int i = start; i < end; i++)
            out[i] = BlkSchlsEqEuroNoDiv(sptprice[i], strike[i], rate[i], volatility[i], otime[i], otype[i], 0);
}

int main(void)
{
    int h = hartid();
    if (h == 0)
        for (int i = 0; i < numOptions; i++) {
            otype[i] = (data[i].OptionType[0] == 'P') ? 1 : 0;
            sptprice[i] = data[i].s;
            strike[i] = data[i].strike;
            rate[i] = data[i].r;
            volatility[i] = data[i].v;
            otime[i] = data[i].t;
        }
    bsync();
    bs_thread(h, NHARTS, prices);
    bsync();
    if (h != 0) BENCH_END(1);
    int ok = 1;
    for (int i = 0; i < numOptions; i++) {
        fptype priceDelta = data[i].DGrefval - prices[i];
        if (bm_fabs(priceDelta) >= 1e-4) ok = 0;
    }
    bs_thread(0, 1, prices_seq);
    ok &= bench_same(prices, prices_seq, sizeof prices);
    BENCH_END(ok);
}
