/*
 * sb_nohotspot — Crain, Gramoli and Raynal's no-hot-spot non-blocking skip
 * list (Synchrobench skiplists/nohotspot), on NHARTS harts: NHARTS - 1
 * workers and one maintenance hart.
 *
 * The workers touch only the bottom level, a lock-free list: an insert
 * CASes a node in (or revives a logically deleted one by CASing its value
 * back), a delete CASes the value to NULL, and a worker that meets a node
 * being removed helps: it appends a marker node and CASes the predecessor
 * past both. The index levels above are built and torn down by the
 * maintenance hart alone, continuously: it unlinks deleted nodes, raises
 * every third node to a new index node, adds a level on top when it raised
 * one, and drops the lowest index level when deleted tall nodes outnumber
 * the live ones ten to one. So the workers never contend on the upper
 * levels — the hot spots of other skip lists — while one hart walks the
 * whole list again and again, reading lines the others write.
 *
 * Port: Synchrobench's nohotspot_ops.c (sl_do_operation, sl_finish_*),
 * background.c (bg_loop's body, bg_trav_nodes, bg_raise_nlevel,
 * bg_raise_ilevel, bg_lower_ilevel, bg_help_remove, bg_remove) and
 * skiplist.c (node_new, inode_new, set_new, set_size) as they are, without
 * the garbage collector (USE_GC off: nodes from bump pools, never reused);
 * CAS (gcc's __sync, a full barrier) from LR/SC; bg_loop's usleep(0) a
 * short pause; keys k + 1, key 0 being the head's; the maintenance hart's
 * new index node before the pointer that publishes it (fence w,w), which
 * x86 gives for free. The maintenance hart runs as as_set.h's
 * AS_BACKGROUND.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the bottom level sorted over
 * its nodes that are not markers, every index level sorted, each index node
 * over the index node or the node of its own key.
 *
 * Reference: T. Crain, V. Gramoli and M. Raynal, "No hot spot non-blocking
 * skip list", ICDCS 2013; V. Gramoli, "More than you ever wanted to know
 * about synchronization: Synchrobench", PPoPP 2015.
 */
#define AS_BACKGROUND
#include "as_set.h"

#define MAX_LEVELS 128

typedef uint64_t sl_key_t;
typedef void *val_t;

typedef volatile struct sl_node node_t;
struct sl_node {
    sl_key_t key;
    val_t val;
    struct sl_node *prev;
    struct sl_node *next;
    unsigned int level;
    unsigned int marker;
};

typedef volatile struct sl_inode inode_t;
struct sl_inode {
    struct sl_inode *right;
    struct sl_inode *down;
    struct sl_node *node;
};

static struct { inode_t *top; node_t *head; int raises; uint8_t pad[44]; } set_ __attribute__((aligned(64)));
static node_t head_node __attribute__((aligned(64)));
static inode_t top_inode __attribute__((aligned(64)));
#define set (&set_)

// Markers and failed inserts take nodes too; the index is rebuilt as nodes
// come and go.
DEFINE_POOL(nodes, struct sl_node, 3 * AS_POOL_NODES);
DEFINE_POOL(inodes, struct sl_inode, 4 * AS_POOL_NODES);

#define CAS(a, o, n) (conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)) == (uint64_t)(o))
#define WW() __asm__ volatile("fence w,w" ::: "memory")

typedef enum { CONTAINS, DELETE, INSERT } sl_optype_t;

// ── skiplist.c ───────────────────────────────────────────────────────────
static node_t *node_new(sl_key_t key, val_t val, node_t *prev, node_t *next, unsigned int level)
{
    node_t *node = (node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key; node->val = val;
    node->prev = (struct sl_node *)prev; node->next = (struct sl_node *)next;
    node->level = level; node->marker = 0;
    return node;
}

static inode_t *inode_new(inode_t *right, inode_t *down, node_t *node)
{
    inode_t *inode = (inode_t *)pool_alloc(&inodes);
    if (!inode) cosim_fail(__LINE__);
    inode->right = (struct sl_inode *)right; inode->down = (struct sl_inode *)down;
    inode->node = (struct sl_node *)node;
    return inode;
}

// ── background.c ─────────────────────────────────────────────────────────
static int bg_non_deleted, bg_tall_deleted;

static void bg_help_remove(node_t *prev, node_t *node)
{
    node_t *n, *new_;
    if (node->val != (val_t)node || node->marker) return;
    n = node->next;
    while (NULL == n || !n->marker) {
        new_ = node_new(0, NULL, node, n, 0);
        new_->val = (val_t)new_;
        new_->marker = 1;
        (void)CAS(&node->next, n, new_);
        n = node->next;
    }
    if (prev->next != node || prev->marker) return;
    (void)CAS(&prev->next, node, n->next);
}

static void bg_remove(node_t *prev, node_t *node)
{
    if (0 == node->level) {                 /* only remove short nodes */
        (void)CAS(&node->val, NULL, node);
        if (node->val == (val_t)node) bg_help_remove(prev, node);
    }
}

static void bg_trav_nodes(void)
{
    node_t *prev = set->head, *node = prev->next;
    while (NULL != node) {
        bg_remove(prev, node);
        if (NULL != node->val && (val_t)node != node->val) ++bg_non_deleted;
        else if (node->level >= 1) ++bg_tall_deleted;
        prev = node;
        node = node->next;
    }
}

static int bg_raise_nlevel(inode_t *inode)
{
    int raised = 0;
    node_t *prev, *node, *next;
    inode_t *inew, *above, *above_prev;
    above = above_prev = inode;
    prev = set->head;
    node = set->head->next;
    if (NULL == node) return 0;
    next = node->next;
    while (NULL != next) {
        if ((val_t)node != node->val) {     /* don't raise deleted nodes */
            if (prev->level == 0 && node->level == 0 && next->level == 0) {
                raised = 1;
                while (above && above->node->key < node->key) {
                    above = above->right;
                    if (above != inode->right) above_prev = above_prev->right;
                }
                inew = inode_new(above_prev->right, NULL, node);
                WW();
                above_prev->right = (struct sl_inode *)inew;
                node->level = 1;
                above_prev = inode = above = inew;
            }
        }
        prev = node;
        node = next;
        next = next->next;
    }
    return raised;
}

static int bg_raise_ilevel(inode_t *iprev, inode_t *iprev_tall, int height)
{
    int raised = 0;
    inode_t *index, *inext, *inew, *above, *above_prev;
    above = above_prev = iprev_tall;
    index = iprev->right;
    while (NULL != index && NULL != (inext = index->right)) {
        while (index->node->val == (val_t)index->node) {     /* skip deleted nodes */
            iprev->right = (struct sl_inode *)inext;
            if (NULL == inext) break;
            index = inext;
            inext = inext->right;
        }
        if (NULL == inext) break;
        if (iprev->node->level <= (unsigned)height && index->node->level <= (unsigned)height &&
            inext->node->level <= (unsigned)height) {
            raised = 1;
            while (above && above->node->key < index->node->key) {
                above = above->right;
                if (above != iprev_tall->right) above_prev = above_prev->right;
            }
            inew = inode_new(above_prev->right, index, index->node);
            WW();
            above_prev->right = (struct sl_inode *)inew;
            index->node->level = (unsigned)height + 1;
            above_prev = above = iprev_tall = inew;
        }
        iprev = index;
        index = inext;
    }
    return raised;
}

static void bg_lower_ilevel(inode_t *new_low)
{
    while (NULL != new_low) {               /* remove the lowest index level */
        new_low->down = NULL;
        --new_low->node->level;
        new_low = new_low->right;
    }
}

static inline void cpause_bg(void) { for (int i = 0; i < 64; i++) __asm__ volatile("nop"); }   /* usleep(0) */

static void set_background(volatile int64_t *stop)
{
    inode_t *inode, *inew, *inodes[MAX_LEVELS];
    int raised = 0, threshold, i;
    while (!*stop) {
        cpause_bg();
        for (i = 0; i < MAX_LEVELS; i++) inodes[i] = NULL;
        bg_non_deleted = 0;
        bg_tall_deleted = 0;
        bg_trav_nodes();                    /* physical deletes */
        inode = set->top;                   /* the first index node of each level */
        for (i = (int)set->head->level - 1; i >= 0; i--) {
            inodes[i] = inode;
            inode = inode->down;
        }
        raised = bg_raise_nlevel(inodes[0]);
        if (raised && 1 == set->head->level) {
            inew = inode_new(NULL, set->top, set->head);
            WW();
            set->top = inew;
            ++set->head->level;
            inodes[1] = set->top;
        }
        for (i = 0; i < (int)set->head->level - 1; i++)
            raised = bg_raise_ilevel(inodes[i], inodes[i + 1], i + 1);
        if (raised) {
            inew = inode_new(NULL, set->top, set->head);
            WW();
            set->top = inew;
            ++set->head->level;
        }
        threshold = bg_non_deleted * 10;    /* if needed, remove the lowest index level */
        if (bg_tall_deleted > threshold && NULL != inodes[1]) bg_lower_ilevel(inodes[1]);
    }
}

// ── nohotspot_ops.c ──────────────────────────────────────────────────────
static int sl_finish_contains(sl_key_t key, node_t *node, val_t node_val)
{
    return key == node->key && NULL != node_val;
}

static int sl_finish_delete(sl_key_t key, node_t *node, val_t node_val)
{
    if (node->key != key) return 0;
    if (NULL == node_val) return 0;         /* already logically deleted */
    while (1) {                             /* until we or someone else deletes */
        node_val = node->val;
        if (NULL == node_val || (val_t)node == node_val) return 0;
        else if (CAS(&node->val, node_val, NULL)) return 1;
    }
}

static int sl_finish_insert(sl_key_t key, val_t val, node_t *node, val_t node_val, node_t *next)
{
    int result = -1;
    if (node->key == key) {
        if (NULL == node_val) { if (CAS(&node->val, node_val, val)) result = 1; }
        else result = 0;
    } else {
        node_t *new_ = node_new(key, val, node, next, 0);
        if (CAS(&node->next, next, new_)) {
            if (NULL != next) next->prev = (struct sl_node *)new_;   /* safe */
            result = 1;
        }                                   /* else node_delete(new) */
    }
    return result;
}

static int sl_do_operation(sl_optype_t optype, sl_key_t key, val_t val)
{
    inode_t *item = NULL, *next_item = NULL;
    node_t *node = NULL, *next = NULL;
    val_t node_val = NULL, next_val = NULL;
    int result = 0;
    item = set->top;                        /* an entry point to the node level */
    while (1) {
        next_item = item->right;
        if (NULL == next_item || next_item->node->key > key) {
            next_item = item->down;
            if (NULL == next_item) { node = item->node; break; }
        } else if (next_item->node->key == key) {
            node = item->node;
            break;
        }
        item = next_item;
    }
    while (1) {                             /* the right node and next */
        while (node == (node_val = node->val)) node = node->prev;
        next = node->next;
        if (NULL != next) {
            next_val = next->val;
            if ((node_t *)next_val == next) {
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
    set->head = &head_node;
    head_node.key = 0; head_node.val = NULL; head_node.prev = NULL; head_node.next = NULL;
    head_node.level = 1; head_node.marker = 0;
    set->top = &top_inode;
    top_inode.right = NULL; top_inode.down = NULL; top_inode.node = (struct sl_node *)&head_node;
    set->raises = 0;
}
static int set_insert(int64_t k) { return sl_do_operation(INSERT, (sl_key_t)k + 1, (val_t)(k + 1)); }
static int set_delete(int64_t k) { return sl_do_operation(DELETE, (sl_key_t)k + 1, NULL); }
static int set_find(int64_t k)   { return sl_do_operation(CONTAINS, (sl_key_t)k + 1, NULL); }

static long set_size(void)          /* set_size(set, 1): the live nodes */
{
    long size = 0;
    for (node_t *node = set->head; NULL != node; node = node->next)
        if (NULL != node->val && (val_t)node != node->val) size++;
    return size;
}

static int set_sane(void)
{
    sl_key_t last = 0;
    for (node_t *n = set->head->next; n != NULL; n = n->next) {
        if (n->marker) continue;
        if (n->key <= last) return 0;
        last = n->key;
    }
    for (inode_t *lvl = set->top; lvl != NULL; lvl = lvl->down) {
        sl_key_t prev = 0;
        for (inode_t *i = lvl; i != NULL; i = i->right) {
            if (i != lvl && i->node->key <= prev) return 0;
            prev = i->node->key;
            if (i->down != NULL && i->down->node != i->node) return 0;
        }
    }
    return 1;
}

int main(void) { as_run(); }
