/*
 * as_ht_java — Java's ConcurrentHashMap as ASCYLIB has it (hashtable-java,
 * concurrent_hash_map2), on NHARTS harts.
 *
 * A key's low bits choose a segment; each segment is a small chained hash
 * table with a lock, a size and a size limit. A get takes no lock: it reads
 * the segment pointer, the table and walks the chain. A put or remove first
 * looks without the lock and fails early (RO_FAIL), then spins on a trylock
 * of the segment, re-reading the segment pointer on every try, and inserts
 * at a chain's tail or unlinks. A put that reaches the size limit resizes:
 * it builds a segment of twice the buckets — keeping each chain's last run
 * of nodes that stay together, cloning the rest — adds its node and
 * publishes the new segment in the old one's place. The old segment's lock
 * is never released: a hart spinning on it moves to the new segment, and a
 * get still walking the old table finds it unchanged.
 *
 * Port: ASCYLIB's concurrent_hash_map2.c (chm_new, chm_seg_new,
 * chm_seg_rehash, chm_get, chm_contains, chm_put, chm_rem, chm_size) as it
 * is, with RO_FAIL (its default) and no prefetching (its default); ASCYLIB's
 * default TAS trylock (a CAS, from LR/SC, a full barrier) and a release fence
 * on unlock; a new node's fields before it is linked and a new segment's
 * before it is published (fence w,w; ASCYLIB fences new nodes only on
 * Tilera), which x86 gives for free; 4 segments of 2 buckets, load factor 1
 * (ASCYLIB's test makes 128 segments, sized to its initial set), so the
 * harts share segments and every segment resizes as it fills; keys and
 * values k + 1; 32-byte nodes (ASCYLIB's) from a bump pool, segments and
 * tables from a bump arena, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest every node in the segment and
 * bucket its key hashes to, no key twice, every segment's size its nodes,
 * below its limit, and its lock free.
 *
 * Reference: D. Lea, java.util.concurrent.ConcurrentHashMap (JDK 6/7);
 * T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define CHM_NUM_SEGMENTS 4
#define CHM_CAPACITY     8                  /* 2 buckets a segment */
#define CHM_LOAD_FACTOR  1

typedef int64_t skey_t;
typedef int64_t sval_t;
typedef volatile uint32_t ptlock_t;

typedef volatile struct chm_node {
    skey_t key;
    sval_t val;
    uint8_t padding32[8];
    volatile struct chm_node *next;
} chm_node_t;
_Static_assert(sizeof(chm_node_t) == 32, "32-byte nodes");

typedef volatile struct chm_seg {
    union {
        struct {
            size_t num_buckets;
            size_t hash;
            ptlock_t lock;
            uint32_t modifications;
            uint32_t size;
            float load_factor;
            uint32_t size_limit;
            chm_node_t **table;
        };
        uint8_t padding[64];
    };
} __attribute__((aligned(64))) chm_seg_t;

typedef struct chm {
    union {
        struct {
            size_t num_segments;
            size_t hash;
            int hash_seed;
            chm_seg_t *volatile *segments;
        };
        uint8_t padding[64];
    };
} __attribute__((aligned(64))) chm_t;

DEFINE_POOL(nodes, chm_node_t, AS_POOL_NODES + 1024);   /* inserts and rehash clones */

// memalign(64, n): whole lines from a bump arena, never freed.
#define ARENA_LINES 512
static struct { uint8_t b[64]; } arena[ARENA_LINES] __attribute__((aligned(64)));
static volatile int64_t arena_next;
static void *memalign64(size_t bytes)
{
    int64_t n = (int64_t)((bytes + 63) / 64);
    int64_t i = conc_faa64(&arena_next, n);
    if (i + n > ARENA_LINES) cosim_fail(__LINE__);
    return (void *)&arena[i];
}

static chm_t *the_set;

#define WW() __asm__ volatile("fence w,w" ::: "memory")

// ASCYLIB's default lock (lock_if.h, TAS): trylock is one CAS.
static inline int TRYLOCK_A(ptlock_t *l) { return conc_cas32(l, 0, 1) == 0; }
static inline void UNLOCK_A(ptlock_t *l)
{
    __asm__ volatile("fence rw,w" ::: "memory");
    *l = 0;
}

static int floor_log_2(unsigned int n)
{
    int pos = 0;
    if (n >= 1 << 16) { n >>= 16; pos += 16; }
    if (n >= 1 << 8)  { n >>= 8;  pos += 8; }
    if (n >= 1 << 4)  { n >>= 4;  pos += 4; }
    if (n >= 1 << 2)  { n >>= 2;  pos += 2; }
    if (n >= 1 << 1)  {           pos += 1; }
    return (n == 0) ? -1 : pos;
}

static inline int hash(skey_t key, int hash_seed) { return (int)(key >> hash_seed); }

static chm_seg_t *chm_seg_new(size_t capacity, float load_factor)
{
    chm_seg_t *seg = (chm_seg_t *)memalign64(sizeof(chm_seg_t));
    seg->table = (chm_node_t **)memalign64(capacity * sizeof(chm_node_t *));
    seg->num_buckets = capacity;
    seg->hash = capacity - 1;
    seg->modifications = 0;
    seg->size = 0;
    seg->load_factor = load_factor;
    seg->size_limit = (uint32_t)(seg->load_factor * (float)capacity);
    if (seg->size_limit == 0) seg->size_limit = 1;
    for (size_t i = 0; i < seg->num_buckets; i++) seg->table[i] = NULL;
    seg->lock = 0;
    return seg;
}

static chm_t *chm_new(size_t capacity, size_t num_segments)
{
    chm_t *chm = (chm_t *)memalign64(sizeof(chm_t));
    if (capacity < num_segments) capacity = num_segments;
    chm->num_segments = num_segments;
    chm->segments = (chm_seg_t *volatile *)memalign64(chm->num_segments * sizeof(chm_seg_t *));
    chm->hash = chm->num_segments - 1;
    chm->hash_seed = floor_log_2((unsigned int)chm->num_segments);
    if (capacity % chm->num_segments != 0) cosim_fail(__LINE__);
    size_t capacity_seg = capacity / chm->num_segments;
    for (size_t s = 0; s < chm->num_segments; s++) chm->segments[s] = chm_seg_new(capacity_seg, CHM_LOAD_FACTOR);
    return chm;
}

static chm_node_t *chm_node_new(skey_t key, sval_t val, chm_node_t *next)
{
    chm_node_t *node = (chm_node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key;
    node->val = val;
    node->next = next;
    WW();                                           /* its fields before it is linked */
    return node;
}

static void chm_seg_rehash(chm_t *set, int seg_num, chm_node_t *new_)
{
    chm_seg_t *seg_old = set->segments[seg_num];
    chm_seg_t *seg_new = chm_seg_new(seg_old->num_buckets << 1, seg_old->load_factor);
    int mask_new = (int)seg_new->hash;
    for (size_t b = 0; b < seg_old->num_buckets; b++) {
        chm_node_t *curr = seg_old->table[b];
        if (curr != NULL) {
            chm_node_t *next = curr->next;
            int idx = hash(curr->key, set->hash_seed) & mask_new;
            if (next == NULL) {                     /* single node on list */
                seg_new->table[idx] = curr;
            } else {                                /* reuse consecutive sequence at same slot */
                chm_node_t *last_run = curr;
                int last_idx = idx;
                for (chm_node_t *last = next; last != NULL; last = last->next) {
                    int k = hash(last->key, set->hash_seed) & mask_new;
                    if (k != last_idx) {
                        last_idx = k;
                        last_run = last;
                    }
                }
                seg_new->table[last_idx] = last_run;
                for (chm_node_t *p = curr; p != last_run; p = p->next) {   /* clone remaining */
                    int k = hash(p->key, set->hash_seed) & mask_new;
                    chm_node_t *n = chm_node_new(p->key, p->val, seg_new->table[k]);
                    seg_new->table[k] = n;
                }
            }
        }
    }
    int new_idx = hash(new_->key, set->hash_seed) & mask_new;  /* add the new node */
    new_->next = seg_new->table[new_idx];
    seg_new->table[new_idx] = new_;
    seg_new->size = seg_old->size + 1;
    WW();                                           /* the new segment before it is published */
    set->segments[seg_num] = seg_new;
}

static sval_t chm_get(chm_t *set, skey_t key)
{
    chm_seg_t *seg = set->segments[key & (skey_t)set->hash];
    chm_node_t **bucket = &seg->table[hash(key, set->hash_seed) & (int)seg->hash];
    chm_node_t *curr = *bucket;
    while (curr != NULL) {
        if (curr->key == key) return curr->val;
        curr = curr->next;
    }
    return 0;
}

static inline int chm_contains(chm_t *set, chm_seg_t *seg, skey_t key)
{
    chm_node_t **bucket = &seg->table[hash(key, set->hash_seed) & (int)seg->hash];
    chm_node_t *curr = *bucket;
    while (curr != NULL) {
        if (curr->key == key) return 1;
        curr = curr->next;
    }
    return 0;
}

static int chm_put(chm_t *set, skey_t key, sval_t val)
{
    chm_seg_t *seg;
    ptlock_t *seg_lock;
    int seg_num = (int)(key & (skey_t)set->hash);
    seg = set->segments[seg_num];                   /* RO_FAIL */
    if (chm_contains(set, seg, key) != 0) return 0;
    do {
        seg = set->segments[seg_num];
        seg_lock = &seg->lock;
    } while (!TRYLOCK_A(seg_lock));
    chm_node_t **bucket = &seg->table[hash(key, set->hash_seed) & (int)seg->hash];
    chm_node_t *curr = *bucket;
    chm_node_t *pred = NULL;
    while (curr != NULL) {
        if (curr->key == key) {
            UNLOCK_A(seg_lock);
            return 0;
        }
        pred = curr;
        curr = curr->next;
    }
    chm_node_t *n = chm_node_new(key, val, NULL);
    uint32_t sizepp = seg->size + 1;
    if (sizepp >= seg->size_limit) {
        chm_seg_rehash(set, seg_num, n);            /* the old segment stays locked */
    } else {
        if (pred != NULL) pred->next = n;
        else *bucket = n;
        seg->size = sizepp;
        UNLOCK_A(seg_lock);
    }
    return 1;
}

static sval_t chm_rem(chm_t *set, skey_t key)
{
    chm_seg_t *seg;
    ptlock_t *seg_lock;
    int seg_num = (int)(key & (skey_t)set->hash);
    seg = set->segments[seg_num];                   /* RO_FAIL */
    if (chm_contains(set, seg, key) == 0) return 0;
    do {
        seg = set->segments[seg_num];
        seg_lock = &seg->lock;
    } while (!TRYLOCK_A(seg_lock));
    chm_node_t **bucket = &seg->table[hash(key, set->hash_seed) & (int)seg->hash];
    chm_node_t *curr = *bucket;
    chm_node_t *pred = NULL;
    while (curr != NULL) {
        if (curr->key == key) {
            if (pred != NULL) pred->next = curr->next;
            else *bucket = curr->next;
            seg->size--;
            UNLOCK_A(seg_lock);
            return curr->val;
        }
        pred = curr;
        curr = curr->next;
    }
    UNLOCK_A(seg_lock);
    return 0;
}

static size_t chm_size(chm_t *set)              /* not linearizable */
{
    size_t size = 0;
    for (size_t s = 0; s < set->num_segments; s++) {
        chm_seg_t *seg = set->segments[s];
        for (size_t i = 0; i < seg->num_buckets; i++)
            for (chm_node_t *curr = seg->table[i]; curr != NULL; curr = curr->next) size++;
    }
    return size;
}

static void set_init(void) { the_set = chm_new(CHM_CAPACITY, CHM_NUM_SEGMENTS); }
static int  set_insert(int64_t k) { return chm_put(the_set, k + 1, k + 1); }
static int  set_delete(int64_t k) { return chm_rem(the_set, k + 1) != 0; }
static int  set_find(int64_t k)   { return chm_get(the_set, k + 1) != 0; }
static long set_size(void)        { return (long)chm_size(the_set); }

// At rest: every node in the segment and bucket its key hashes to, its value
// its key, no key twice; each segment's size its nodes, below its limit; no
// segment lock held.
static int set_sane(void)
{
    uint8_t seen[AS_KEYS + 2] = {0};
    for (size_t s = 0; s < the_set->num_segments; s++) {
        chm_seg_t *seg = the_set->segments[s];
        uint32_t n = 0;
        if (seg->lock || seg->hash != seg->num_buckets - 1) return 0;
        for (size_t i = 0; i < seg->num_buckets; i++)
            for (chm_node_t *c = seg->table[i]; c != NULL; c = c->next) {
                if (c->key < 1 || c->key > AS_KEYS || c->val != c->key || seen[c->key]++) return 0;
                if ((size_t)(c->key & (skey_t)the_set->hash) != s) return 0;
                if ((size_t)(hash(c->key, the_set->hash_seed) & (int)seg->hash) != i) return 0;
                n++;
            }
        if (n != seg->size || seg->size >= seg->size_limit) return 0;
    }
    return 1;
}

int main(void) { as_run(); }
