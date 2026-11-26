/*
 * sp_radix — SPLASH-2 RADIX (splash2x kernels/radix), on NHARTS harts.
 *
 * Integer radix sort. For each digit every hart histograms its keys; the
 * harts combine their histograms up a binary prefix tree, each node handed
 * on with a flag (SPLASH's SETPAUSE / WAITPAUSE: one hart sets it, another
 * spins on it), and down again for each hart's ranks; then every hart
 * scatters its keys to their ranks in the other array, all over it.
 *
 * Port: the original's slave_sort, prefix tree and key generator
 * (product_mod_46); the flags as a line each, set with release and waited
 * for with acquire, the barrier as bench.h's. Fewer keys and a smaller radix.
 *
 * Check: the original's (sorted), the keys a permutation of the input (sum
 * and xor), and the same sort on hart 0 alone giving the same array.
 *
 * Reference: S. C. Woo et al., "The SPLASH-2 programs", ISCA 1995.
 */
#include "bench.h"

#define NUM_KEYS   4096
#define RADIXV     64
#define LOG2_RADIX 6
#define MAX_KEY    (1L << 20)
#define RADIX_S    8388608.0e0
#define RADIX      70368744177664.0e0
#define SEED       314159265.0e0
#define RATIO      1220703125.0e0

typedef struct {
    volatile long done;
    long          pad[7];
    long          densities[RADIXV];
    long          ranks[RADIXV];
} __attribute__((aligned(64))) prefix_node_t;

typedef struct {
    long          key[2][NUM_KEYS];
    prefix_node_t prefix_tree[2 * NHARTS];
    long          rank_me[NHARTS][RADIXV];
    long          rank_ff[NHARTS][RADIXV];
    long          key_density[NHARTS][RADIXV];
    long          final;
} data_t;
static data_t P, R;

static void SETPAUSE(volatile long *f)   { __asm__ volatile("fence rw,w" ::: "memory"); *f = 1; }
static void WAITPAUSE(volatile long *f)  { while (*f == 0) __asm__ volatile("" ::: "memory"); __asm__ volatile("fence r,rw" ::: "memory"); }
static void CLEARPAUSE(volatile long *f) { *f = 0; }

static double product_mod_46(double t1, double t2)
{
    double a1 = (double)((long)(t1 / RADIX_S)), a2 = t1 - a1 * RADIX_S;
    double b1 = (double)((long)(t2 / RADIX_S)), b2 = t2 - b1 * RADIX_S;
    t1 = a1 * b2 + a2 * b1;
    t2 = (double)((long)(t1 / RADIX_S));
    t2 = t1 - t2 * RADIX_S;
    t1 = t2 * RADIX_S + a2 * b2;
    t2 = (double)((long)(t1 / RADIX));
    return t1 - t2 * RADIX;
}

static double ran_num_init(unsigned long k, double b, double t)
{
    while (k != 0) {
        unsigned long j = k >> 1;
        if ((j << 1) != k) b = product_mod_46(b, t);
        t = product_mod_46(t, t);
        k = j;
    }
    return b;
}

static void init_keys(long *key_from, long key_start, long key_stop)
{
    double ran_num = ran_num_init((key_start << 2) + 1, SEED, RATIO);
    double sum = ran_num / RADIX;
    for (long i = key_start; i < key_stop; i++) {
        ran_num = product_mod_46(ran_num, RATIO); sum = sum + ran_num / RADIX;
        ran_num = product_mod_46(ran_num, RATIO); sum = sum + ran_num / RADIX;
        ran_num = product_mod_46(ran_num, RATIO); sum = sum + ran_num / RADIX;
        key_from[i] = (long)((sum / 4.0) * MAX_KEY);
        ran_num = product_mod_46(ran_num, RATIO);
        sum = ran_num / RADIX;
    }
}

static long max_digits(void)
{
    long temp = 1, key_val = MAX_KEY;
    for (;;) { key_val = key_val / RADIXV; if (key_val == 0) return temp; temp++; }
}

static void slave_sort(data_t *g, long MyNum, long nproc, int par)
{
    long key_start = NUM_KEYS * MyNum / nproc, key_stop = NUM_KEYS * (MyNum + 1) / nproc;
    long from = 0, to = 1;
    long *key_density = g->key_density[MyNum], *rank_me_mynum = g->rank_me[MyNum], *rank_ff_mynum = g->rank_ff[MyNum];
    long digits = max_digits();
    prefix_node_t *pt = g->prefix_tree;

    init_keys(g->key[from], key_start, key_stop);
    psync(par);
    for (long loopnum = 0; loopnum < digits; loopnum++) {
        long shiftnum = loopnum * LOG2_RADIX, bb = (RADIXV-1) << shiftnum;
        for (long i = 0; i < RADIXV; i++) rank_me_mynum[i] = 0;
        long *key_from = g->key[from], *key_to = g->key[to];
        for (long i = key_start; i < key_stop; i++) rank_me_mynum[(key_from[i] & bb) >> shiftnum]++;
        key_density[0] = rank_me_mynum[0];
        for (long i = 1; i < RADIXV; i++) key_density[i] = key_density[i-1] + rank_me_mynum[i];
        psync(par);

        prefix_node_t *n = &pt[MyNum], *r, *l;
        for (long i = 0; i < RADIXV; i++) { n->densities[i] = key_density[i]; n->ranks[i] = rank_me_mynum[i]; }
        long offset = MyNum, level = nproc >> 1, base = nproc;
        if ((MyNum & 0x1) == 0) SETPAUSE(&pt[base + (offset >> 1)].done);
        while ((offset & 0x1) != 0) {
            offset >>= 1;
            r = n;
            l = n - 1;
            n = &pt[base + offset];
            WAITPAUSE(&n->done);
            CLEARPAUSE(&n->done);
            if (offset != (level - 1)) {
                for (long i = 0; i < RADIXV; i++) {
                    n->densities[i] = r->densities[i] + l->densities[i];
                    n->ranks[i] = r->ranks[i] + l->ranks[i];
                }
            } else {
                for (long i = 0; i < RADIXV; i++) n->densities[i] = r->densities[i] + l->densities[i];
            }
            base += level;
            level >>= 1;
            if ((offset & 0x1) == 0) SETPAUSE(&pt[base + (offset >> 1)].done);
        }
        psync(par);

        prefix_node_t *my_node, *their_node;
        if (MyNum != (nproc - 1)) {
            offset = MyNum; level = nproc; base = 0;
            while ((offset & 0x1) != 0) { offset >>= 1; base += level; level >>= 1; }
            my_node = &pt[base + offset];
            offset >>= 1; base += level; level >>= 1;
            while ((offset & 0x1) != 0) { offset >>= 1; base += level; level >>= 1; }
            their_node = &pt[base + offset];
            WAITPAUSE(&my_node->done);
            CLEARPAUSE(&my_node->done);
            for (long i = 0; i < RADIXV; i++) my_node->densities[i] = their_node->densities[i];
        } else {
            my_node = &pt[(2 * nproc) - 2];
        }
        offset = MyNum; level = nproc; base = 0;
        while ((offset & 0x1) != 0) {
            SETPAUSE(&pt[base + offset - 1].done);
            offset >>= 1; base += level; level >>= 1;
        }
        offset = MyNum; level = nproc; base = 0;
        for (long i = 0; i < RADIXV; i++) rank_ff_mynum[i] = 0;
        while (offset != 0) {
            if ((offset & 0x1) != 0) {
                l = &pt[base + offset - 1];
                for (long i = 0; i < RADIXV; i++) rank_ff_mynum[i] += l->ranks[i];
            }
            base += level; level >>= 1; offset >>= 1;
        }
        for (long i = 1; i < RADIXV; i++) rank_ff_mynum[i] += my_node->densities[i - 1];
        psync(par);

        for (long i = key_start; i < key_stop; i++) {
            long this_key = (key_from[i] & bb) >> shiftnum;
            key_to[rank_ff_mynum[this_key]] = key_from[i];
            rank_ff_mynum[this_key]++;
        }
        if (loopnum != digits - 1) { from ^= 1; to ^= 1; }
        psync(par);
    }
    if (MyNum == 0) g->final = to;
}

int main(void)
{
    int h = hartid();
    bsync();
    slave_sort(&P, h, NHARTS, 1);
    if (h != 0) BENCH_END(1);
    slave_sort(&R, 0, 1, 0);
    long *k = P.key[P.final], sum = 0, x = 0, rsum = 0, rx = 0;
    static long in[NUM_KEYS];
    init_keys(in, 0, NUM_KEYS);
    int ok = 1;
    for (long i = 0; i < NUM_KEYS - 1; i++) if (k[i] > k[i + 1]) ok = 0;
    for (long i = 0; i < NUM_KEYS; i++) { sum += k[i]; x ^= k[i] * 0x9e3779b97f4a7c15UL; rsum += in[i]; rx ^= in[i] * 0x9e3779b97f4a7c15UL; }
    ok &= sum == rsum && x == rx;
    ok &= bench_same(k, R.key[R.final], sizeof P.key[0]);
    BENCH_END(ok);
}
