// as_set.h — the workload and check of the ASCYLIB set ports (sw/tests/as_*).
//
// A port includes this, then defines:
//   set_init()        an empty set (run by hart 0)
//   set_insert(k)     1 if k was not there and is now
//   set_delete(k)     1 if k was there and is not now
//   set_find(k)       1 if k is there
//   set_size()        elements, by a walk (at rest)
//   set_sane()        the structure's own invariants (at rest)
// and main() { as_run(); }.
//
// A structure maintained by a thread of its own (Synchrobench's no-hot-spot
// skip list) defines AS_BACKGROUND and set_background(stop): the last hart
// runs it, looping until *stop, while the others do the workload; it stops
// when they are done, before the check.
//
// Hart 0 fills the set with half the keys; then every hart does AS_OPS
// operations at random on the same AS_KEYS keys: AS_UPDATE per cent updates,
// half of them inserts, the rest finds. Every hart counts, per key, the
// inserts and deletes that succeeded. At the end each key's count over all
// harts must be 0 or 1 and say whether the key is in the set, and the size
// must be their sum: an insert or delete lost or doubled under a race shows.
#pragma once
#include "bench.h"

#ifndef AS_KEYS
#define AS_KEYS   64
#endif
#ifndef AS_OPS
#define AS_OPS    400
#endif
#ifndef AS_UPDATE
#define AS_UPDATE 60
#endif

// Nodes enough for every insert to allocate one, none ever reused.
#define AS_POOL_NODES (AS_KEYS + NHARTS * AS_OPS + 8)

// CAS on a pointer-sized word, returning what was there (ASCYLIB's CAS_PTR).
#define CAS_PTR(a, o, n) ((void *)conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)))

static void set_init(void);
static int  set_insert(int64_t k);
static int  set_delete(int64_t k);
static int  set_find(int64_t k);
static long set_size(void);
static int  set_sane(void);

static int64_t as_net[NHARTS][AS_KEYS] __attribute__((aligned(64)));

#ifdef AS_BACKGROUND
static void set_background(volatile int64_t *stop);
static volatile int64_t as_stop __attribute__((aligned(64)));
static volatile int64_t as_done __attribute__((aligned(64)));
#endif

static void as_run(void)
{
    int h = hartid();
    if (h == 0) {
        set_init();
        for (int64_t k = 0; k < AS_KEYS; k += 2) if (set_insert(k)) as_net[0][k]++;
    }
    bsync();
#ifdef AS_BACKGROUND
    if (h == NHARTS - 1) {
        set_background(&as_stop);
        bsync();
        BENCH_END(1);
    }
#endif
    uint64_t s = 0x9e3779b97f4a7c15ULL * (uint64_t)(h + 1);
    for (int i = 0; i < AS_OPS; i++) {
        uint64_t r = bench_rand(&s);
        int64_t k = (int64_t)(r % AS_KEYS);
        int op = (int)((r >> 32) % 100);
        if (op < AS_UPDATE / 2) { if (set_insert(k)) as_net[h][k]++; }
        else if (op < AS_UPDATE) { if (set_delete(k)) as_net[h][k]--; }
        else (void)set_find(k);
    }
#ifdef AS_BACKGROUND
    if (conc_faa64(&as_done, 1) == NHARTS - 2) as_stop = 1;    /* the last worker */
#endif
    bsync();
    if (h != 0) BENCH_END(1);
    int ok = set_sane();
    long members = 0;
    for (int64_t k = 0; k < AS_KEYS; k++) {
        int64_t n = 0;
        for (int j = 0; j < NHARTS; j++) n += as_net[j][k];
        int in = set_find(k);
        if (!(n == 0 || n == 1) || n != in) ok = 0;
        members += in;
    }
    ok &= set_size() == members;
    BENCH_END(ok);
}
