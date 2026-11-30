/*
 * sb_rotating — Dick, Fekete and Gramoli's rotating skip list (Synchrobench
 * skiplists/rotating), on NHARTS harts: NHARTS - 1 workers and one
 * maintenance hart.
 *
 * The no-hot-spot design (sb_nohotspot) with its index inside the nodes:
 * every node carries a wheel, an array of MAX_LEVELS successor pointers,
 * and index level i of a node is wheel slot (zero + i) mod MAX_LEVELS, zero
 * being a global counter. The workers touch only the bottom level, a
 * lock-free list — insert CASes a node in or revives a deleted one, delete
 * CASes the value to NULL and, when the maintenance hart has asked for it,
 * claims the node and unlinks it itself, appending a marker as the others
 * do when they meet a node being removed. The maintenance hart alone builds
 * the index: it raises every third node a level by linking it into a wheel
 * slot, adds levels on top, unlinks deleted index nodes, and drops the
 * lowest level without touching the others — it nulls that slot in every
 * node and turns the wheel by incrementing zero.
 *
 * Port: Synchrobench's nohotspot_ops.c (sl_do_operation, sl_finish_*),
 * background.c (bg_loop's body, bg_trav_nodes, get_index_above,
 * bg_raise_ilevel, bg_lower_ilevel, bg_help_remove, bg_remove) and
 * skiplist.c (node_new, marker_new, set_new, set_size) as they are, its
 * search descending to wheel level zero rather than 0, as written; without
 * the garbage collector (nodes from a bump pool, never reused); CAS
 * (atomic_ops' full-barrier CAS) from LR/SC; bg_loop's sleep a short pause
 * (Synchrobench's test sleeps 50 ms between passes over a million keys);
 * keys k + 1, key 0 being the head's; every store pair that
 * Synchrobench orders with a compiler barrier ordered (fence w,w), which
 * x86 gives for free — a node in a slot before it is linked, a slot nulled
 * before a level is added, a level's slots nulled before the wheel turns.
 * The maintenance hart runs as as_set.h's AS_BACKGROUND.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the bottom level sorted over
 * its nodes that are not markers, and every index level sorted and free of
 * markers.
 *
 * Reference: I. Dick, A. Fekete and V. Gramoli, "A skip list for
 * multicore", Concurrency and Computation: Practice and Experience 29(4),
 * 2017; V. Gramoli, "More than you ever wanted to know about
 * synchronization: Synchrobench", PPoPP 2015.
 */
#define AS_BACKGROUND
#include "as_set.h"

#define MAX_LEVELS 20
#define IDX(_i, _z) (((_z) + (_i)) % MAX_LEVELS)

typedef volatile struct sl_node node_t;
struct sl_node {
    unsigned long level;
    struct sl_node *prev;
    struct sl_node *next;
    unsigned long key;
    void *val;
    struct sl_node *succs[MAX_LEVELS];
    unsigned long marker;
    unsigned long raise_or_remove;
};

static struct { node_t *head; uint8_t pad[56]; } set_ __attribute__((aligned(64)));
#define set (&set_)
static volatile unsigned long sl_zero __attribute__((aligned(64)));

// Inserts, the markers of removals, and failed inserts take nodes.
DEFINE_POOL(nodes, struct sl_node, 2 * AS_POOL_NODES);

#define CAS(a, o, n) (conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)) == (uint64_t)(o))
#define WW() __asm__ volatile("fence w,w" ::: "memory")

typedef enum { CONTAINS, DELETE, INSERT } sl_optype_t;

static volatile int bg_should_delete;
static int bg_non_deleted, bg_deleted, bg_tall_deleted;

// ── skiplist.c ───────────────────────────────────────────────────────────
static node_t *node_new(unsigned long key, void *val, node_t *prev, node_t *next, unsigned int level)
{
    node_t *node = (node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key;
    node->val = val;
    node->prev = (struct sl_node *)prev;
    node->next = (struct sl_node *)next;
    node->level = level;
    node->marker = 0;
    node->raise_or_remove = 0;
    for (unsigned long i = 0; i < MAX_LEVELS; i++) node->succs[i] = NULL;
    return node;
}

static node_t *marker_new(node_t *prev, node_t *next)
{
    node_t *node = (node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = 0;
    node->val = (void *)node;
    node->prev = (struct sl_node *)prev;
    node->next = (struct sl_node *)next;
    node->level = 0;
    node->marker = 1;
    for (unsigned long i = 0; i < MAX_LEVELS; i++) node->succs[i] = NULL;
    return node;
}

// ── background.c ─────────────────────────────────────────────────────────
static void bg_help_remove(node_t *prev, node_t *node)
{
    node_t *n, *new_, *prev_next;
    if (node->val != (void *)node || node->marker) return;
    n = node->next;
    while (NULL == n || !n->marker) {
        new_ = marker_new(node, n);
        (void)CAS(&node->next, n, new_);
        n = node->next;
    }
    if (prev->next != node || prev->marker) return;
    (void)CAS(&prev->next, node, n->next);          /* remove the nodes */
    prev_next = prev->next;                         /* the prev pointer need not be exact */
    if (NULL != prev_next) prev_next->prev = (struct sl_node *)prev;
}

static void bg_remove(node_t *prev, node_t *node)
{
    if (0 == node->level) {                         /* only remove short nodes */
        (void)CAS(&node->val, NULL, node);
        if (node->val == (void *)node) bg_help_remove(prev, node);
    }
}

static void get_index_above(node_t *above_head, node_t **above_prev, node_t **above_next,
                            unsigned long i, unsigned long key, unsigned long zero)
{
    while (*above_next && (*above_next)->key < key) {
        *above_next = (*above_next)->succs[IDX(i, zero)];
        if (*above_next != above_head->succs[IDX(i, zero)]) *above_prev = (*above_prev)->succs[IDX(i, zero)];
    }
}

static int bg_trav_nodes(void)
{
    node_t *prev, *node, *next;
    node_t *above_head = set->head, *above_prev, *above_next;
    unsigned long zero = sl_zero;
    int raised = 0;
    above_prev = above_next = above_head;
    prev = set->head;
    node = prev->next;
    if (NULL == node) return 0;
    next = node->next;
    while (NULL != next) {
        if (NULL == node->val) {
            bg_remove(prev, node);
            if (node->level >= 1) ++bg_tall_deleted;
            ++bg_deleted;
        } else if (node->val != (void *)node) {
            if (0 == prev->level && 0 == node->level && 0 == next->level && CAS(&node->raise_or_remove, 0, 1)) {
                node->level = 1;
                raised = 1;
                get_index_above(above_head, &above_prev, &above_next, 0, node->key, zero);
                node->succs[IDX(0, zero)] = (struct sl_node *)above_next;
                WW();                               /* make sure above happens first */
                above_prev->succs[IDX(0, zero)] = (struct sl_node *)node;
                above_next = above_prev = above_head = node;
            }
        }
        if (NULL != node->val && (void *)node != node->val) ++bg_non_deleted;
        prev = node;
        node = next;
        next = next->next;
    }
    return raised;
}

static int bg_raise_ilevel(int h)
{
    int raised = 0;
    unsigned long zero = sl_zero;
    node_t *index, *inext, *iprev = set->head;
    node_t *above_next, *above_prev, *above_head;
    above_next = above_prev = above_head = set->head;
    index = iprev->succs[IDX(h - 1, zero)];
    if (NULL == index) return raised;
    while (NULL != (inext = index->succs[IDX(h - 1, zero)])) {
        while (index->val == (void *)index) {       /* skip deleted nodes */
            iprev->succs[IDX(h - 1, zero)] = (struct sl_node *)inext;
            WW();                                   /* do removal before level decrementing */
            --index->level;
            if (NULL == inext) break;
            index = inext;
            inext = inext->succs[IDX(h - 1, zero)];
        }
        if (NULL == inext) break;
        if (iprev->level <= (unsigned long)h && index->level == (unsigned long)h && inext->level <= (unsigned long)h &&
            index->val != (void *)index && NULL != index->val) {
            raised = 1;
            get_index_above(above_head, &above_prev, &above_next, h, index->key, zero);
            index->succs[IDX(h, zero)] = (struct sl_node *)above_next;
            WW();                                   /* link index to above_next first */
            above_prev->succs[IDX(h, zero)] = (struct sl_node *)index;
            ++index->level;
            above_next = above_prev = above_head = index;
        }
        iprev = index;
        index = index->succs[IDX(h - 1, zero)];
    }
    return raised;
}

static void bg_lower_ilevel(void)
{
    unsigned long zero = sl_zero;
    node_t *node = set->head, *node_next = node;
    if (node->level - 2 <= sl_zero) return;         /* no more room to lower */
    while (node) {                                  /* decrement the level of all nodes */
        node_next = node->succs[IDX(0, zero)];
        if (!node->marker) {
            if (node->level > 0) {
                if (1 == node->level && node->raise_or_remove) node->raise_or_remove = 0;
                node->succs[IDX(0, zero)] = NULL;   /* null out the ptr for level being removed */
                --node->level;
            }
        }
        node = node_next;
    }
    WW();                                           /* do all of the above first */
    ++sl_zero;                                      /* remove the lowest index level */
}

static inline void bg_sleep(void) { for (int i = 0; i < 64; i++) __asm__ volatile("nop"); }

static void set_background(volatile int64_t *stop)
{
    node_t *head = set->head;
    int raised = 0, threshold;
    unsigned long i, zero;
    while (!*stop) {
        bg_sleep();
        zero = sl_zero;
        bg_non_deleted = 0;
        bg_deleted = 0;
        bg_tall_deleted = 0;
        raised = bg_trav_nodes();                   /* deletes and raises on the node level */
        if (raised && 1 == head->level) {           /* add a new index level */
            head->succs[IDX(head->level, zero)] = NULL;
            WW();                                   /* nullify BEFORE we increase the level */
            ++head->level;
        }
        for (i = 0; (i + 1) < set->head->level; i++) {      /* raise the index level nodes */
            raised = bg_raise_ilevel((int)i + 1);
            if (((i + 1) == (head->level - 1) && raised) && head->level < MAX_LEVELS) {
                head->succs[IDX(head->level, zero)] = NULL;
                WW();
                ++head->level;
            }
        }
        threshold = bg_non_deleted * 10;            /* if needed, remove the lowest index level */
        if (bg_tall_deleted > threshold && head->level > 1) bg_lower_ilevel();
        bg_should_delete = bg_deleted > bg_non_deleted * 3;
    }
}

// ── nohotspot_ops.c ──────────────────────────────────────────────────────
static int sl_finish_contains(unsigned long key, node_t *node, void *node_val)
{
    return key == node->key && NULL != node_val;
}

static int sl_finish_delete(unsigned long key, node_t *node, void *node_val)
{
    int result = -1;
    if (node->key != key) {
        result = 0;
    } else if (NULL != node_val) {
        while (1) {                                 /* until we or someone else deletes */
            node_val = node->val;
            if (NULL == node_val || (void *)node == node_val) {
                result = 0;
                break;
            } else if (CAS(&node->val, node_val, NULL)) {
                result = 1;
                if (bg_should_delete && CAS(&node->raise_or_remove, 0, 1)) bg_remove(node->prev, node);
                break;
            }
        }
    } else {
        result = 0;                                 /* already logically deleted */
    }
    return result;
}

static int sl_finish_insert(unsigned long key, void *val, node_t *node, void *node_val, node_t *next)
{
    int result = -1;
    node_t *new_, *temp;
    if (node->key == key) {
        if (NULL == node_val) {
            if (CAS(&node->val, node_val, val)) result = 1;
        } else {
            result = 0;
        }
    } else {
        new_ = node_new(key, val, node, next, 0);
        if (CAS(&node->next, next, new_)) {
            if (NULL != next) {
                temp = next->prev;
                (void)CAS(&next->prev, temp, new_);
            }
            result = 1;
        }                                           /* else node_delete(new) */
    }
    return result;
}

static int sl_do_operation(sl_optype_t optype, unsigned long key, void *val)
{
    node_t *item = NULL, *next_item = NULL, *node = NULL, *next = NULL;
    node_t *head = set->head;
    void *node_val = NULL, *next_val = NULL;
    int result = 0;
    unsigned long zero, i;
    zero = sl_zero;
    i = set->head->level - 1;
    item = head;                                    /* an entry point to the node level */
    while (1) {
        next_item = item->succs[IDX(i, zero)];
        if (NULL == next_item || next_item->key > key) {
            next_item = item;
            if (zero == i) {
                node = item;
                break;
            } else {
                --i;
            }
        }
        item = next_item;
    }
    while (1) {                                     /* the right node and next */
        while (node == (node_val = node->val)) node = node->prev;
        next = node->next;
        if (NULL != next) {
            next_val = next->val;
            if (next_val == (void *)next) {
                bg_help_remove(node, next);
                continue;
            }
        }
        if (NULL == next || next->key > key) {
            if (CONTAINS == optype) result = sl_finish_contains(key, node, node_val);
            else if (DELETE == optype) result = sl_finish_delete(key, node, node_val);
            else result = sl_finish_insert(key, val, node, node_val, next);
            if (-1 != result) break;
            continue;
        }
        node = next;
    }
    return result;
}

// ── the harness ──────────────────────────────────────────────────────────
static void set_init(void)
{
    sl_zero = 0;
    set->head = node_new(0, NULL, NULL, NULL, 1);
    bg_should_delete = 1;                           /* bg_loop's start */
}
static int set_insert(int64_t k) { return sl_do_operation(INSERT, (unsigned long)k + 1, (void *)(k + 1)); }
static int set_delete(int64_t k) { return sl_do_operation(DELETE, (unsigned long)k + 1, NULL); }
static int set_find(int64_t k)   { return sl_do_operation(CONTAINS, (unsigned long)k + 1, NULL); }

static long set_size(void)                          /* set_size(set, 1): the live nodes */
{
    long size = 0;
    for (node_t *node = set->head->next; NULL != node; node = node->next)
        if (node != node->val && NULL != node->val) ++size;
    return size;
}

static int set_sane(void)
{
    unsigned long last = 0, zero = sl_zero;
    for (node_t *n = set->head->next; n != NULL; n = n->next) {
        if (n->marker) continue;
        if (n->key <= last) return 0;
        last = n->key;
    }
    for (unsigned long i = 0; i < set->head->level; i++) {         /* every index level */
        last = 0;
        for (node_t *n = set->head->succs[IDX(i, zero)]; n != NULL; n = n->succs[IDX(i, zero)]) {
            if (n->marker || n->key <= last) return 0;
            last = n->key;
        }
    }
    return 1;
}

int main(void) { as_run(); }
