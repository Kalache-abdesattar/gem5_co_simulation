/*
 * ps_canneal — PARSEC 3.0 canneal, on NHARTS harts.
 *
 * Simulated annealing of a chip's routing cost. Every hart picks pairs of
 * elements at random, works out what swapping their locations would cost
 * from their nets' locations, and swaps them if that pays (or by chance,
 * less often as the temperature falls), with no lock: a swap checks one
 * element's location pointer out (sets it to a marker, by CAS), swaps the
 * other's by CAS, and checks the first back in; anyone reading a checked-out
 * pointer waits. A barrier ends each temperature step.
 *
 * Port: the original's annealer_thread::Run, accept_move,
 * calculate_delta_routing_cost, netlist_elem::swap_cost and
 * routing_cost_given_loc, netlist parsing and element order, AtomicPtr's
 * Get/Swap/Checkout/Checkin, and MersenneTwister.h's MTRand (seeded by hart
 * id, the original's seed++ under a lock). Checkin is a release store: the
 * original means it to be (atomic_store_rel_ptr) but a typo
 * (ENABLE_TRHEADS) leaves it plain, which only x86 forgives. Input:
 * input_simdev's 100.nets; 1,600 swaps a step (simdev: 100), 300 degrees,
 * 6 steps (simdev: 2).
 *
 * Check: the run is not deterministic, so: at the end every element has a
 * location and no two the same (a lost or doubled swap breaks this), and
 * swaps were made. (At these temperatures nearly every move is taken, as in
 * PARSEC's simdev input, so the cost need not fall.)
 *
 * Reference: C. Bienia et al., "The PARSEC benchmark suite", PACT 2008.
 */
#include "bench.h"

#define SWAPS_PER_TEMP 1600
#define START_TEMP     300
#define TEMP_STEPS     6
#define MAX_ELEMS      256
#define MAX_FAN        32
#define ATOMIC_NULL    ((location_t *)1)

static const char netlist_text[] =
#include "ps_canneal_data.inc"
;

typedef struct { int x, y; } location_t;
typedef struct {
    location_t *volatile present_loc;
    int nfanin, nfanout;
    int fanin[MAX_FAN], fanout[MAX_FAN];
    char name[8];
} __attribute__((aligned(64))) netlist_elem;

static netlist_elem elems[MAX_ELEMS];
static location_t locations[MAX_ELEMS];
static int num_elements, max_x, max_y, chip_size, unused_elem;

// ---- MTRand (MersenneTwister.h) ------------------------------------------
#define MT_N 624
#define MT_M 397
typedef struct { uint32_t state[MT_N]; uint32_t *pNext; int left; } MTRand;
static inline uint32_t hiBit(uint32_t u) { return u & 0x80000000UL; }
static inline uint32_t loBit(uint32_t u) { return u & 0x00000001UL; }
static inline uint32_t loBits(uint32_t u) { return u & 0x7fffffffUL; }
static inline uint32_t mixBits(uint32_t u, uint32_t v) { return hiBit(u) | loBits(v); }
static inline uint32_t twist(uint32_t m, uint32_t s0, uint32_t s1) { return m ^ (mixBits(s0,s1)>>1) ^ (-loBit(s1) & 0x9908b0dfUL); }
static void mt_reload(MTRand *r)
{
    uint32_t *p = r->state;
    int i;
    for (i = MT_N - MT_M; i--; ++p) *p = twist(p[MT_M], p[0], p[1]);
    for (i = MT_M; --i; ++p) *p = twist(p[MT_M-MT_N], p[0], p[1]);
    *p = twist(p[MT_M-MT_N], p[0], r->state[0]);
    r->left = MT_N; r->pNext = r->state;
}
static void mt_seed(MTRand *r, uint32_t seed)
{
    uint32_t *s = r->state, *q = r->state;
    *s++ = seed & 0xffffffffUL;
    for (int i = 1; i < MT_N; ++i) { *s++ = (1812433253UL * (*q ^ (*q >> 30)) + i) & 0xffffffffUL; q++; }
    mt_reload(r);
}
static uint32_t mt_randInt(MTRand *r)
{
    if (r->left == 0) mt_reload(r);
    --r->left;
    uint32_t s1 = *r->pNext++;
    s1 ^= (s1 >> 11);
    s1 ^= (s1 << 7) & 0x9d2c5680UL;
    s1 ^= (s1 << 15) & 0xefc60000UL;
    return s1 ^ (s1 >> 18);
}
static uint32_t mt_randIntN(MTRand *r, uint32_t n)
{
    uint32_t used = n, i;
    used |= used >> 1; used |= used >> 2; used |= used >> 4; used |= used >> 8; used |= used >> 16;
    do i = mt_randInt(r) & used; while (i > n);
    return i;
}
static double mt_rand(MTRand *r) { return (double)mt_randInt(r) * (1.0/4294967295.0); }
static MTRand rngs[NHARTS];
static long rng_rand(MTRand *r, int max) { return mt_randIntN(r, max - 1); }

// ---- AtomicPtr ------------------------------------------------------------
static location_t *loc_get(netlist_elem *e)
{
    location_t *val;
    do {
        val = e->present_loc;
        __asm__ volatile("fence r,rw" ::: "memory");      /* atomic_load_acq_ptr */
    } while (val == ATOMIC_NULL);
    return val;
}
static location_t *loc_private_set(netlist_elem *e, location_t *x)
{
    location_t *val;
    do val = loc_get(e);
    while (conc_cas64((volatile uint64_t *)&e->present_loc, (uint64_t)val, (uint64_t)x) != (uint64_t)val);
    return val;
}
static void loc_checkin(netlist_elem *e, location_t *x)
{
    __asm__ volatile("fence rw,w" ::: "memory");
    e->present_loc = x;
}
static void swap_locations(netlist_elem *a, netlist_elem *b)
{
    netlist_elem *first = a < b ? a : b, *last = a < b ? b : a;
    location_t *valFirst = loc_private_set(first, ATOMIC_NULL);       /* Checkout */
    location_t *valLast = loc_private_set(last, valFirst);
    loc_checkin(first, valLast);
}

// ---- netlist --------------------------------------------------------------
static const char *tok(const char *p, char *out)
{
    while (*p == ' ' || *p == '\n') p++;
    int n = 0;
    while (*p && *p != ' ' && *p != '\n') { if (n < 7) out[n++] = *p; p++; }
    out[n] = 0;
    return p;
}
static int to_int(const char *s) { int v = 0; while (*s) v = v * 10 + (*s++ - '0'); return v; }
static int str_eq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static int create_elem_if_necessary(const char *name)
{
    for (int i = 0; i < unused_elem; i++) if (str_eq(elems[i].name, name)) return i;
    int i = unused_elem++;
    for (int k = 0; k < 8; k++) { elems[i].name[k] = name[k]; if (!name[k]) break; }
    return i;
}

static void netlist_load(void)
{
    char t[8];
    const char *p = netlist_text;
    p = tok(p, t); num_elements = to_int(t);
    p = tok(p, t); max_x = to_int(t);
    p = tok(p, t); max_y = to_int(t);
    chip_size = max_x * max_y;
    int i_elem = 0;
    for (int x = 0; x < max_x; x++)
        for (int y = 0; y < max_y; y++) {
            location_t *loc = &locations[i_elem];
            loc->x = x; loc->y = y;
            elems[i_elem].present_loc = loc;
            i_elem++;
        }
    for (;;) {
        p = tok(p, t);
        if (!t[0]) break;
        int present = create_elem_if_necessary(t);
        p = tok(p, t);                                 /* type, unused */
        for (;;) {
            p = tok(p, t);
            if (!t[0] || str_eq(t, "END")) break;
            int fin = create_elem_if_necessary(t);
            elems[present].fanin[elems[present].nfanin++] = fin;
            elems[fin].fanout[elems[fin].nfanout++] = present;
            if (elems[present].nfanin >= MAX_FAN || elems[fin].nfanout >= MAX_FAN) cosim_fail(__LINE__);
        }
    }
}

static double routing_cost_given_loc(netlist_elem *e, location_t loc)
{
    double fanin_cost = 0, fanout_cost = 0;
    for (int i = 0; i < e->nfanin; ++i) {
        location_t *l = loc_get(&elems[e->fanin[i]]);
        fanin_cost += bm_fabs(loc.x - l->x);
        fanin_cost += bm_fabs(loc.y - l->y);
    }
    for (int i = 0; i < e->nfanout; ++i) {
        location_t *l = loc_get(&elems[e->fanout[i]]);
        fanout_cost += bm_fabs(loc.x - l->x);
        fanout_cost += bm_fabs(loc.y - l->y);
    }
    return fanin_cost + fanout_cost;
}

static double swap_cost(netlist_elem *e, location_t *old_loc, location_t *new_loc)
{
    double no_swap = 0, yes_swap = 0;
    for (int i = 0; i < e->nfanin; ++i) {
        location_t *l = loc_get(&elems[e->fanin[i]]);
        no_swap += bm_fabs(old_loc->x - l->x); no_swap += bm_fabs(old_loc->y - l->y);
        yes_swap += bm_fabs(new_loc->x - l->x); yes_swap += bm_fabs(new_loc->y - l->y);
    }
    for (int i = 0; i < e->nfanout; ++i) {
        location_t *l = loc_get(&elems[e->fanout[i]]);
        no_swap += bm_fabs(old_loc->x - l->x); no_swap += bm_fabs(old_loc->y - l->y);
        yes_swap += bm_fabs(new_loc->x - l->x); yes_swap += bm_fabs(new_loc->y - l->y);
    }
    return yes_swap - no_swap;
}

static double total_routing_cost(void)
{
    double rval = 0;
    for (int i = 0; i < unused_elem; i++) rval += routing_cost_given_loc(&elems[i], *loc_get(&elems[i]));
    return rval / 2;
}

static netlist_elem *get_random_element(long *elem_id, long different_from, MTRand *rng)
{
    long id = rng_rand(rng, chip_size);
    while (id == different_from) id = rng_rand(rng, chip_size);
    *elem_id = id;
    return &elems[id];
}

// ---- annealer_thread::Run -------------------------------------------------
static long swaps[NHARTS * 8] __attribute__((aligned(64)));   /* moves taken, a line per hart */
enum { accepted_good, accepted_bad, rejected };

static int accept_move(double delta_cost, double T, MTRand *rng)
{
    if (delta_cost < 0) return accepted_good;
    double random_value = mt_rand(rng);
    double boltzman = bm_exp(-delta_cost/T);
    return boltzman > random_value ? accepted_bad : rejected;
}

static void Run(void)
{
    MTRand *rng = &rngs[hartid()];
    int moves_per_thread_temp = SWAPS_PER_TEMP / NHARTS;
    double T = START_TEMP;
    long a_id, b_id;
    netlist_elem *a = get_random_element(&a_id, -1, rng);
    netlist_elem *b = get_random_element(&b_id, -1, rng);
    (void)a;
    for (int temp_steps_completed = 0; temp_steps_completed < TEMP_STEPS; temp_steps_completed++) {
        T = T / 1.5;
        for (int i = 0; i < moves_per_thread_temp; i++) {
            a = b; a_id = b_id;
            b = get_random_element(&b_id, a_id, rng);
            location_t *a_loc = loc_get(a), *b_loc = loc_get(b);
            double delta_cost = swap_cost(a, a_loc, b_loc) + swap_cost(b, b_loc, a_loc);
            int m = accept_move(delta_cost, T, rng);
            if (m != rejected) { swap_locations(a, b); swaps[hartid() * 8]++; }
        }
        bsync();
    }
}

static double cost0;

int main(void)
{
    int h = hartid();
    if (h == 0) { netlist_load(); cost0 = total_routing_cost(); }
    mt_seed(&rngs[h], (uint32_t)h);
    bsync();
    Run();
    if (h != 0) BENCH_END(1);
    static uint8_t used[MAX_ELEMS];
    int ok = 1;
    for (int i = 0; i < chip_size; i++) {
        location_t *l = elems[i].present_loc;
        if (l < &locations[0] || l >= &locations[chip_size]) { ok = 0; continue; }
        used[l - locations]++;
    }
    for (int i = 0; i < chip_size; i++) ok &= used[i] == 1;
    long n = 0;
    for (int j = 0; j < NHARTS; j++) n += swaps[j * 8];
    ok &= n > 0 && total_routing_cost() > 0 && cost0 > 0;
    BENCH_END(ok);
}
