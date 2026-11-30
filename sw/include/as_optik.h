// as_optik.h — OPTIK locks (ASCYLIB include/optik.h) for the bare-metal RISC-V
// ports (sw/tests/as_*optik*).
//
// An OPTIK lock is a version number and a lock in one word: a hart reads the
// version, works optimistically, then locks only if the version has not moved
// since ("trylock_version"), so it validates and locks with one CAS. The two
// versions ASCYLIB builds:
//
//   OPTIK_INTEGER (1, default)  one 64-bit word, odd while locked; lock and
//                               unlock each add one
//   OPTIK_TICKET  (0)           a ticket lock, {version, ticket} in a 64-bit
//                               word: locked while they differ; lock takes a
//                               ticket (32-bit fetch-and-add), unlock bumps
//                               the version; trylock_version CASes all 64 bits
//
// Define OPTIK_VERSION before including this to choose.
//
// What changes from x86 (where ASCYLIB runs): its unlock is a plain store,
// a release only under TSO, and its optimistic readers read the version, then
// the data, relying on loads staying in order. RVWMO keeps neither, so:
//   optik_unlock      fence rw,w before the store (release)
//   OPTIK_READ(v)     the version's load, then fence r,r, so the data read
//                     after it is no older than the version
//   OPTIK_RECHECK     fence r,r before a version is read again to validate
// The CASes (conc_cas64) are full barriers, as x86's lock cmpxchg is.
#pragma once
#include "conc.h"

#define OPTIK_TICKET   0
#define OPTIK_INTEGER  1
#ifndef OPTIK_VERSION
#define OPTIK_VERSION  OPTIK_INTEGER
#endif

#define OPTIK_FENCE_RR() __asm__ volatile("fence r,r" ::: "memory")
#define OPTIK_REL()      __asm__ volatile("fence rw,w" ::: "memory")
// ASCYLIB's cpause/OPTIK_PAUSE/DO_PAUSE: a short spin.
static inline void cpause(int n) { for (int i = 0; i < n; i++) __asm__ volatile("nop"); }
#define OPTIK_PAUSE() cpause(16)
#define DO_PAUSE()    cpause(64)

static inline uint64_t optik_fai64(volatile uint64_t *p, int64_t d)
{
    uint64_t old;
    __asm__ volatile("amoadd.d.aqrl %0, %2, (%1)" : "=r"(old) : "r"(p), "r"(d) : "memory");
    return old;
}
static inline uint32_t optik_fai32(volatile uint32_t *p, int32_t d)
{
    uint32_t old;
    __asm__ volatile("amoadd.w.aqrl %0, %2, (%1)" : "=r"(old) : "r"(p), "r"(d) : "memory");
    return old;
}

#if OPTIK_VERSION == OPTIK_INTEGER

#define OPTIK_INIT    0
#define OPTIK_LOCKED  0x1ULL
#define OPTIK_DELETED ((uint64_t)-1)
typedef volatile uint64_t optik_t;

// The version, ordered before the reads that follow it.
#define OPTIK_READ(lv) ({ optik_t __v = (lv); OPTIK_FENCE_RR(); __v; })

static inline int optik_is_locked(optik_t ol) { return (ol & OPTIK_LOCKED) != 0; }
static inline int optik_is_deleted(optik_t ol) { return ol == OPTIK_DELETED; }
static inline void optik_init(optik_t *ol) { *ol = 0; }
static inline int optik_is_same_version(optik_t v1, optik_t v2) { return v1 == v2; }

static inline uint64_t optik_get_version_wait(optik_t *ol)
{
    while (1) {
        optik_t olv = *ol;
        if (!optik_is_locked(olv)) { OPTIK_FENCE_RR(); return olv; }
        cpause(128);
    }
}

static inline int optik_trylock_version(optik_t *ol, optik_t ol_old)
{
    if (optik_is_locked(ol_old) || *ol != ol_old) return 0;
    return conc_cas64(ol, ol_old, ol_old + 1) == ol_old;
}

static inline int optik_lock(optik_t *ol)
{
    optik_t ol_old;
    do {
        while (1) {
            ol_old = *ol;
            if (!optik_is_locked(ol_old)) break;
            OPTIK_PAUSE();
        }
    } while (conc_cas64(ol, ol_old, ol_old + 1) != ol_old);
    return 1;
}

static inline int optik_lock_version(optik_t *ol, optik_t ol_old)
{
    optik_t ol_cur;
    do {
        while (1) {
            ol_cur = *ol;
            if (!optik_is_locked(ol_cur)) break;
            OPTIK_PAUSE();
        }
    } while (conc_cas64(ol, ol_cur, ol_cur + 1) != ol_cur);
    return ol_cur == ol_old;
}

static inline int optik_trylock(optik_t *ol)
{
    optik_t ol_new = *ol;
    if (optik_is_locked(ol_new)) return 0;
    return conc_cas64(ol, ol_new, ol_new + 1) == ol_new;
}

static inline void optik_unlock(optik_t *ol) { OPTIK_REL(); *ol = *ol + 1; }
static inline void optik_revert(optik_t *ol) { (void)optik_fai64(ol, -1); }

#elif OPTIK_VERSION == OPTIK_TICKET

typedef union optik {
    struct {
        volatile uint32_t version;     // low word (little-endian)
        volatile uint32_t ticket;
    };
    volatile uint64_t to_uint64;
} optik_v_t;
typedef volatile optik_v_t optik_t;
#define OPTIK_INIT {{0}}

static inline optik_v_t optik_load(optik_t *ol)
{
    optik_v_t v; v.to_uint64 = ol->to_uint64; OPTIK_FENCE_RR(); return v;
}
#define OPTIK_READ(lv) optik_load(&(lv))

static inline void optik_init(optik_t *ol) { ol->to_uint64 = 0; }
static inline int optik_is_same_version(optik_t v1, optik_t v2) { return v1.to_uint64 == v2.to_uint64; }
static inline int optik_is_locked(optik_t ol) { return ol.ticket != ol.version; }
static inline int optik_num_queued(optik_t ol) { return (int)(ol.ticket - ol.version); }

static inline int optik_trylock_version(optik_t *ol, optik_t ol_old)
{
    uint32_t version = ol_old.version;
    if (version != ol_old.ticket || version != ol->ticket) return 0;
    optik_t olo = ol_old;
    ol_old.ticket++;
    optik_t oln = ol_old;
    return conc_cas64(&ol->to_uint64, olo.to_uint64, oln.to_uint64) == olo.to_uint64;
}

static inline int optik_lock(optik_t *ol)
{
    uint32_t ticket = optik_fai32(&ol->ticket, 1);
    while (ticket != ol->version) OPTIK_PAUSE();
    __asm__ volatile("fence r,rw" ::: "memory");   // acquire: the version seen
    return 1;
}

static inline int optik_lock_backoff(optik_t *ol)
{
    uint32_t ticket = optik_fai32(&ol->ticket, 1);
    while (1) {
        int distance = (int)(ticket - ol->version);
        if (distance == 0) break;
        uint32_t di = distance > 0 ? (uint32_t)distance : (uint32_t)-distance;
        cpause((int)(di << 4));                     // ASCYLIB: di << 8 cycles
    }
    __asm__ volatile("fence r,rw" ::: "memory");
    return 1;
}

static inline int optik_lock_version(optik_t *ol, optik_t ol_old)
{
    uint32_t ticket = optik_fai32(&ol->ticket, 1);
    while (ticket != ol->version) OPTIK_PAUSE();
    __asm__ volatile("fence r,rw" ::: "memory");
    return ol_old.version == ticket;
}

static inline void optik_unlock(optik_t *ol) { OPTIK_REL(); ol->version = ol->version + 1; }
static inline void optik_revert(optik_t *ol) { (void)optik_fai32(&ol->ticket, -1); }

#else
#error "OPTIK_VERSION: OPTIK_TICKET (0) or OPTIK_INTEGER (1)"
#endif

// Before a version is read again to validate what was read since.
#define OPTIK_RECHECK() OPTIK_FENCE_RR()
