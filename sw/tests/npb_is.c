/*
 * npb_is — NAS Parallel Benchmarks 3.4 IS (integer sort), class S, on NHARTS
 * harts.
 *
 * 65,536 keys below 2,048 are ranked ten times by bucket sort: every hart
 * counts its keys into its own bucket sizes, works out from every hart's
 * where its keys go, scatters them into one shared array, then ranks a share
 * of the buckets. The ranks of five test keys are checked each time, and at
 * the end the keys are put in order and checked sorted.
 *
 * Port: NPB-CPP's OpenMP IS (hpc_workloads/src/npb/NPB-OMP/IS), with
 * USE_BUCKETS: its create_seq, find_my_seed, rank and full_verify, OpenMP's
 * static loops as each hart's share, its dynamic ones as static shares, its
 * threadprivate bucket_ptrs a row per hart.
 *
 * Check: NPB's own: all 51 class S verifications pass (5 test ranks for
 * each of 11 rankings less the first's, and the full sort).
 *
 * Reference: D. Bailey et al., "The NAS Parallel Benchmarks", RNR-91-002;
 * J. Löff et al., NPB-CPP, FGCS 2021.
 */
#include "bench.h"

#define TOTAL_KEYS_LOG_2  16
#define MAX_KEY_LOG_2     11
#define NUM_BUCKETS_LOG_2 9
#define TOTAL_KEYS        (1 << TOTAL_KEYS_LOG_2)
#define MAX_KEY           (1 << MAX_KEY_LOG_2)
#define NUM_BUCKETS       (1 << NUM_BUCKETS_LOG_2)
#define NUM_KEYS          TOTAL_KEYS
#define MAX_ITERATIONS    10
#define TEST_ARRAY_SIZE   5

typedef int INT_TYPE;

static INT_TYPE key_array[NUM_KEYS], key_buff1[MAX_KEY], key_buff2[NUM_KEYS];
static INT_TYPE partial_verify_vals[TEST_ARRAY_SIZE];
static INT_TYPE bucket_size[NHARTS][NUM_BUCKETS] __attribute__((aligned(64)));
static INT_TYPE bucket_ptrs[NHARTS][NUM_BUCKETS] __attribute__((aligned(64)));   /* threadprivate */
static INT_TYPE *key_buff_ptr_global;
static const INT_TYPE test_index_array[TEST_ARRAY_SIZE] = {48427, 17148, 23627, 62548, 4431};
static const INT_TYPE test_rank_array[TEST_ARRAY_SIZE]  = {0, 18, 346, 64917, 65463};
static int passed_verification, failed_verification;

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

static double find_my_seed(int kn, int np, long nn, double s, double a)
{
    if (kn == 0) return s;
    long mq = (nn/4 + np - 1) / np, nq = mq * 4 * kn, kk = nq;
    double t1 = s, t2 = a;
    while (kk > 1) {
        long ik = kk / 2;
        if (2 * ik == kk) { (void)randlc(&t2, t2); kk = ik; }
        else { (void)randlc(&t1, t2); kk = kk - 1; }
    }
    (void)randlc(&t1, t2);
    return t1;
}

static void create_seq(double seed, double a)
{
    int myid = hartid(), num_procs = NHARTS;
    INT_TYPE mq = (NUM_KEYS + num_procs - 1) / num_procs, k1 = mq * myid, k2 = k1 + mq;
    if (k2 > NUM_KEYS) k2 = NUM_KEYS;
    double s = find_my_seed(myid, num_procs, (long)4*NUM_KEYS, seed, a), an = a;
    INT_TYPE k = MAX_KEY/4;
    for (INT_TYPE i = k1; i < k2; i++) {
        double x = randlc(&s, an);
        x += randlc(&s, an);
        x += randlc(&s, an);
        x += randlc(&s, an);
        key_array[i] = k*x;
    }
}

static void rank(int iteration)
{
    int shift = MAX_KEY_LOG_2 - NUM_BUCKETS_LOG_2;
    INT_TYPE num_bucket_keys = (1L << shift);
    int myid = hartid(), num_procs = NHARTS;
    INT_TYPE *key_buff_ptr = key_buff1, *key_buff_ptr2 = key_buff2, *bp = bucket_ptrs[myid];
    int lo, hi;

    if (myid == 0) {
        key_array[iteration] = iteration;
        key_array[iteration+MAX_ITERATIONS] = MAX_KEY - iteration;
        for (int i = 0; i < TEST_ARRAY_SIZE; i++) partial_verify_vals[i] = key_array[test_index_array[i]];
    }
    bsync();

    INT_TYPE *work_buff = bucket_size[myid];
    for (int i = 0; i < NUM_BUCKETS; i++) work_buff[i] = 0;
    span(NUM_KEYS, &lo, &hi);
    for (int i = lo; i < hi; i++) work_buff[key_array[i] >> shift]++;
    bsync();

    bp[0] = 0;
    for (int k = 0; k < myid; k++) bp[0] += bucket_size[k][0];
    for (int i = 1; i < NUM_BUCKETS; i++) {
        bp[i] = bp[i-1];
        for (int k = 0; k < myid; k++) bp[i] += bucket_size[k][i];
        for (int k = myid; k < num_procs; k++) bp[i] += bucket_size[k][i-1];
    }
    for (int i = lo; i < hi; i++) {
        INT_TYPE k = key_array[i];
        key_buff2[bp[k >> shift]++] = k;
    }
    if (myid < num_procs-1)
        for (int i = 0; i < NUM_BUCKETS; i++)
            for (int k = myid+1; k < num_procs; k++) bp[i] += bucket_size[k][i];
    bsync();

    span(NUM_BUCKETS, &lo, &hi);
    for (int i = lo; i < hi; i++) {
        INT_TYPE k1 = i * num_bucket_keys, k2 = k1 + num_bucket_keys;
        for (INT_TYPE k = k1; k < k2; k++) key_buff_ptr[k] = 0;
        INT_TYPE m = (i > 0) ? bp[i-1] : 0;
        for (INT_TYPE k = m; k < bp[i]; k++) key_buff_ptr[key_buff_ptr2[k]]++;
        key_buff_ptr[k1] += m;
        for (INT_TYPE k = k1+1; k < k2; k++) key_buff_ptr[k] += key_buff_ptr[k-1];
    }
    bsync();

    if (myid == 0) {
        for (int i = 0; i < TEST_ARRAY_SIZE; i++) {
            INT_TYPE k = partial_verify_vals[i];
            if (0 < k && k <= NUM_KEYS-1) {
                INT_TYPE key_rank = key_buff_ptr[k-1];
                INT_TYPE want = (i <= 2) ? test_rank_array[i]+iteration : test_rank_array[i]-iteration;
                if (key_rank != want) failed_verification++;
                else passed_verification++;
            }
        }
        if (iteration == MAX_ITERATIONS) key_buff_ptr_global = key_buff_ptr;
    }
}

static int64_t unsorted __attribute__((aligned(64)));

static void full_verify(void)
{
    int myid = hartid(), lo, hi;
    INT_TYPE *bp = bucket_ptrs[myid];
    span(NUM_BUCKETS, &lo, &hi);
    for (int j = lo; j < hi; j++) {
        INT_TYPE k1 = (j > 0) ? bp[j-1] : 0;
        for (INT_TYPE i = k1; i < bp[j]; i++) {
            INT_TYPE k = --key_buff_ptr_global[key_buff2[i]];
            key_array[k] = key_buff2[i];
        }
    }
    bsync();
    span2(1, NUM_KEYS, &lo, &hi);
    int64_t j = 0;
    for (int i = lo; i < hi; i++) if (key_array[i-1] > key_array[i]) j++;
    conc_faa64(&unsorted, j);
    bsync();
    if (myid == 0) {
        if (unsorted != 0) failed_verification++;
        else passed_verification++;
    }
}

int main(void)
{
    bsync();
    create_seq(314159265.00, 1220703125.00);
    bsync();
    rank(1);
    if (hartid() == 0) { passed_verification = 0; failed_verification = 0; }
    for (int iteration = 1; iteration <= MAX_ITERATIONS; iteration++) rank(iteration);
    bsync();
    full_verify();
    BENCH_END(passed_verification == 5*MAX_ITERATIONS + 1 && failed_verification == 0);
}
