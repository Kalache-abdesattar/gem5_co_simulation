/*
 * as_ll_copy — the copy-on-write set (ASCYLIB linkedlist-copy), on NHARTS
 * harts, under ASCYLIB's MCS queue lock.
 *
 * The set is an array behind one pointer. A search reads the pointer and
 * scans the array, with no lock and no retry. An update takes the lock,
 * copies the array with the key added or removed into a fresh one, and
 * swings the pointer to it: readers always see a whole array, the old or the
 * new. The lock is an MCS lock, ASCYLIB's choice for this structure: a
 * hart swaps itself onto the lock's tail and spins on a flag in its own
 * line until its predecessor, unlocking, clears it — a hand-off by a remote
 * store rather than a race for one line.
 *
 * Port: ASCYLIB's copy_on_write.c (cpy_search, cpy_insert, cpy_delete,
 * copy_on_write_size) as it is, with RO_FAIL (its default), and mcs.h
 * (mcs_lock_lock, _unlock) as they are; the array fixed at AS_KEYS entries,
 * as ASCYLIB's test sizes it by the key range; the new array before the
 * pointer to it, and an MCS waiter's flag before its link from the
 * predecessor (fence w,w), with acquire and release fences on the lock,
 * which x86 gives for free; arrays from a bump pool, never reused (ASCYLIB's
 * ssmem frees them).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest no key twice in the array, the
 * lock free.
 *
 * Reference: T. David et al., ASCYLIB, ASPLOS 2015; J. M. Mellor-Crummey
 * and M. L. Scott, "Algorithms for scalable synchronization on
 * shared-memory multiprocessors", ACM TOCS 9(1), 1991.
 */
#include "as_set.h"

// ── ASCYLIB's mcs.h ──────────────────────────────────────────────────────
typedef struct mcs_lock {
    volatile uint64_t waiting;
    struct mcs_lock *volatile next;
} mcs_lock_t;
typedef struct { mcs_lock_t l; uint8_t padding[64 - 16]; } __attribute__((aligned(64))) mcs_lock_local_t;
static mcs_lock_local_t mcs_local[NHARTS];
static inline mcs_lock_t *mcs_get_local(void) { return &mcs_local[hartid()].l; }

static inline mcs_lock_t *swap_ptr(mcs_lock_t *volatile *p, mcs_lock_t *v)
{
    mcs_lock_t *old;
    __asm__ volatile("amoswap.d.aqrl %0, %2, (%1)" : "=r"(old) : "r"(p), "r"(v) : "memory");
    return old;
}

static inline int mcs_lock_lock(mcs_lock_t *lock)
{
    volatile mcs_lock_t *local = mcs_get_local();
    local->next = NULL;
    mcs_lock_t *pred = swap_ptr(&lock->next, (mcs_lock_t *)local);
    if (pred == NULL) return 0;                     /* the lock was free */
    local->waiting = 1;                             /* the word to spin on */
    __asm__ volatile("fence w,w" ::: "memory");     /* ... set before pred can see us */
    pred->next = (mcs_lock_t *)local;
    while (local->waiting != 0) __asm__ volatile("nop");
    __asm__ volatile("fence r,rw" ::: "memory");    /* acquire */
    return 0;
}

static inline int mcs_lock_unlock(mcs_lock_t *lock)
{
    volatile mcs_lock_t *local = mcs_get_local();
    mcs_lock_t *succ;
    if (!(succ = local->next)) {                    /* no successor seen */
        if ((mcs_lock_t *)conc_cas64((volatile uint64_t *)&lock->next, (uint64_t)local, 0) == local) return 0;
        do { succ = local->next; } while (!succ);   /* wait for it to link */
    }
    __asm__ volatile("fence rw,w" ::: "memory");    /* release */
    succ->waiting = 0;
    return 0;
}

// ── ASCYLIB's copy_on_write.c ────────────────────────────────────────────
typedef volatile struct kv { int64_t key; int64_t val; } kv_t;
typedef struct array_ll {
    size_t size;
    kv_t *kvs;
    uint8_t padding[64 - 16];
    kv_t kv[AS_KEYS];                               /* array_ll_fixed_size */
} __attribute__((aligned(64))) array_ll_t;

static struct {
    mcs_lock_t *lock;
    array_ll_t *volatile array;
    uint8_t padding[64 - 16];
} set __attribute__((aligned(64)));
static mcs_lock_t the_lock __attribute__((aligned(64)));

DEFINE_POOL(arrays, array_ll_t, AS_POOL_NODES);

static array_ll_t *array_ll_new(size_t size)
{
    array_ll_t *all = (array_ll_t *)pool_alloc(&arrays);
    if (!all) cosim_fail(__LINE__);
    all->size = size;
    all->kvs = all->kv;
    return all;
}

static int64_t cpy_search(int64_t key)
{
    array_ll_t *all_cur = set.array;
    for (size_t i = 0; i < all_cur->size; i++)
        if (all_cur->kvs[i].key == key) return all_cur->kvs[i].val;
    return 0;
}

static int64_t cpy_delete(int64_t key)
{
    if (cpy_search(key) == 0) return 0;             /* RO_FAIL */
    int64_t removed = 0;
    mcs_lock_lock(set.lock);
    array_ll_t *all_old = set.array;
    array_ll_t *all_new = array_ll_new(all_old->size - 1);
    size_t i, n;
    for (i = 0, n = 0; i < all_old->size; i++, n++) {
        if (all_old->kvs[i].key == key) {
            removed = all_old->kvs[i].val;
            n--;
            continue;
        }
        all_new->kvs[n].key = all_old->kvs[i].key;
        all_new->kvs[n].val = all_old->kvs[i].val;
    }
    if (removed) {
        __asm__ volatile("fence w,w" ::: "memory");  /* the copy before the pointer */
        set.array = all_new;
    }
    mcs_lock_unlock(set.lock);
    return removed;
}

static int cpy_insert(int64_t key, int64_t val)
{
    if (cpy_search(key) != 0) return 0;             /* RO_FAIL */
    mcs_lock_lock(set.lock);
    array_ll_t *all_old = set.array;
    array_ll_t *all_new = array_ll_new(all_old->size + 1);
    size_t i;
    for (i = 0; i < all_old->size; i++) {
        if (all_old->kvs[i].key == key) {
            mcs_lock_unlock(set.lock);
            return 0;
        }
        all_new->kvs[i].key = all_old->kvs[i].key;
        all_new->kvs[i].val = all_old->kvs[i].val;
    }
    all_new->kvs[i].key = key;
    all_new->kvs[i].val = val;
    __asm__ volatile("fence w,w" ::: "memory");
    set.array = all_new;
    mcs_lock_unlock(set.lock);
    return 1;
}

static void set_init(void)
{
    the_lock.next = NULL; the_lock.waiting = 0;
    set.lock = &the_lock;
    set.array = array_ll_new(0);
}
static int  set_insert(int64_t k) { return cpy_insert(k, k + 1); }
static int  set_delete(int64_t k) { return cpy_delete(k) != 0; }
static int  set_find(int64_t k)   { return cpy_search(k) != 0; }
static long set_size(void)        { return (long)set.array->size; }

static int set_sane(void)
{
    array_ll_t *a = set.array;
    if (the_lock.next != NULL || a->size > AS_KEYS) return 0;
    for (size_t i = 0; i < a->size; i++) {
        if (a->kvs[i].val != a->kvs[i].key + 1) return 0;
        for (size_t j = i + 1; j < a->size; j++) if (a->kvs[j].key == a->kvs[i].key) return 0;
    }
    return 1;
}

int main(void) { as_run(); }
