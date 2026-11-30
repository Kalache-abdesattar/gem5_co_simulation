/*
 * as_map_optik — the OPTIK array map (ASCYLIB map-optik), on NHARTS harts.
 *
 * An unsorted array of key/value slots (key 0: free) under one OPTIK lock
 * (sw/include/as_optik.h). An update scans the array with no lock, then
 * locks only if the version has not moved since it began — the CAS that
 * locks validates the scan. A lookup waits for the lock to be free, scans,
 * and when it finds the key, re-reads the version: the value it read counts
 * only if nothing was written meanwhile (a seqlock read). Every hart works
 * on the same few lines: the lock's and the array's.
 *
 * Port: ASCYLIB's set-optik.c (optik_map_contains, _insert, _remove) and
 * set-lock.c (map_new_l, map_size_l) as they are, OPTIK_INTEGER; the
 * version's load ordered before the scan, and the scan before the version's
 * second load (OPTIK_READ, OPTIK_RECHECK), which x86 gives for free. Keys
 * are stored as k + 1, 0 being ASCYLIB's empty slot; AS_KEYS slots, so an
 * insert of a missing key never finds the array full.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the map unlocked, no key in
 * two slots.
 *
 * Reference: R. Guerraoui and V. Trigonakis, "Optimistic concurrency with
 * OPTIK", PPoPP 2016.
 */
#include "as_set.h"
#include "as_optik.h"

typedef struct { volatile int64_t key, val; } key_val_t;

static key_val_t array[AS_KEYS] __attribute__((aligned(64)));
static optik_t lock_word[8] __attribute__((aligned(64)));      // a line of its own
static struct { key_val_t *array; size_t size; optik_t *lock; uint8_t pad[40]; } map __attribute__((aligned(64)));

static int64_t optik_map_contains(int64_t key)
{
    size_t i;
restart:;
    optik_t version = optik_get_version_wait(map.lock);
    for (i = 0; i < map.size; i++) {
        if (map.array[i].key == key) {
            int64_t val = map.array[i].val;
            OPTIK_RECHECK();
            if (optik_is_same_version(version, *map.lock)) return val;
            goto restart;
        }
    }
    return 0;
}

static int optik_map_insert(int64_t key, int64_t val)
{
    optik_t version;
restart:
    version = OPTIK_READ(*map.lock);
    int free_idx = -1;
    for (size_t i = 0; i < map.size; i++) {
        int64_t ck = map.array[i].key;
        if (ck == key) return 0;
        else if (ck == 0) free_idx = (int)i;
    }
    if (!optik_trylock_version(map.lock, version)) {
        DO_PAUSE();
        goto restart;
    }
    int res = 0;
    if (free_idx >= 0) {
        map.array[free_idx].key = key;
        map.array[free_idx].val = val;
        res = 1;
    }
    optik_unlock(map.lock);
    return res;
}

static int64_t optik_map_remove(int64_t key)
{
    optik_t version;
restart:
    version = OPTIK_READ(*map.lock);
    for (size_t i = 0; i < map.size; i++) {
        if (map.array[i].key == key) {
            if (!optik_trylock_version(map.lock, version)) {
                DO_PAUSE();
                goto restart;
            }
            int64_t val = map.array[i].val;
            map.array[i].key = 0;
            optik_unlock(map.lock);
            return val;
        }
    }
    return 0;
}

static void set_init(void)
{
    map.array = array; map.size = AS_KEYS; map.lock = &lock_word[0];
    for (int i = 0; i < AS_KEYS; i++) { array[i].key = 0; array[i].val = 0; }
    optik_init(map.lock);
}
static int set_insert(int64_t k) { return optik_map_insert(k + 1, k + 1); }
static int set_delete(int64_t k) { return optik_map_remove(k + 1) != 0; }
static int set_find(int64_t k)   { return optik_map_contains(k + 1) != 0; }

static long set_size(void)
{
    long size = 0;
    for (size_t i = 0; i < map.size; i++) size += (map.array[i].key != 0);
    return size;
}

static int set_sane(void)
{
    if (optik_is_locked(*map.lock)) return 0;
    for (size_t i = 0; i < map.size; i++) {
        int64_t k = map.array[i].key;
        if (k == 0) continue;
        if (k < 1 || k > AS_KEYS || map.array[i].val != k) return 0;
        for (size_t j = i + 1; j < map.size; j++) if (map.array[j].key == k) return 0;
    }
    return 1;
}

int main(void) { as_run(); }
