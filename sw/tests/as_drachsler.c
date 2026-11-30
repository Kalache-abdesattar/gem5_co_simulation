/*
 * as_drachsler — Drachsler, Vechev and Yahav's logical-ordering binary
 * search tree (ASCYLIB bst-drachsler), on NHARTS harts.
 *
 * An internal BST whose nodes are also threaded in key order by pred and
 * succ pointers. The tree only guides a search; the ordered list decides:
 * a lookup walks the list from where the search ends, so a search misled by
 * a concurrent change of the tree's shape still answers right, and takes no
 * lock. Every node has two locks: one for its succ link (the list), one for
 * its children (the tree). An insert locks its predecessor's succ lock,
 * links into the list, then locks a parent and links into the tree; a
 * delete locks the list around the victim, marks it, and replaces it in the
 * tree — by its successor if it has two children — under up to four tree
 * locks, some taken by trylock and dropped when it fails.
 *
 * Port: ASCYLIB's bst-drachsler.c (bst_search, _contains, _insert, _remove,
 * choose_parent, lock_parent, acquire_tree_locks, remove_from_tree,
 * update_child) as it is, with RO_FAIL (its default) and without
 * rebalancing (its default); ASCYLIB's ticket lock (LOCK=TICKET), an
 * acquire fence after its spin and a release fence before its unlock; a
 * node's fields before it is linked, and a moved successor's children
 * before it is (fence w,w), which x86 gives for free; nodes from a bump
 * pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the tree a binary search tree
 * with consistent parent pointers, its in-order walk the succ list, every
 * node unmarked and unlocked.
 *
 * Reference: D. Drachsler, M. Vechev and E. Yahav, "Practical concurrent
 * binary search trees via logical ordering", PPoPP 2014; T. David et al.,
 * ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define MAX_KEY INT64_MAX
#define MIN_KEY INT64_MIN

typedef union {                                     /* ASCYLIB's struct ticket_st */
    struct { volatile uint32_t ticket, curr; };
    volatile uint64_t word;
} ptlock_t;

typedef struct node_t node_t;
struct node_t {
    node_t *volatile left;
    node_t *volatile right;
    node_t *volatile parent;
    node_t *volatile succ;
    node_t *volatile pred;
    ptlock_t tree_lock;
    ptlock_t succ_lock;
    int64_t key;
    int64_t value;
    volatile uint8_t mark;
    uint8_t padding[128 - 5 * 8 - 2 * 8 - 8 - 8 - 1];
} __attribute__((aligned(64)));

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
static node_t *root;

// ASCYLIB's ticket lock (lock_if.h, TICKET; it picks it on its SPARC
// machine): take a ticket, wait for it; trylock one CAS of the whole word
// when nobody holds or waits. Its default TAS lock livelocks here under
// gem5's fixed timing: acquire_tree_locks drops n's tree lock when its
// trylock fails and takes it back a few cycles later, while the hart that
// holds the other lock waits for n's in lock_parent and, a snoop's round
// trip away, always finds it taken (4 harts, SN-F in gem5; TTAS the same on
// 8 out-of-order harts). A ticket lock serves the waiter first.
static inline void PAUSE(void) { for (int i = 0; i < 16; i++) __asm__ volatile("nop"); }
static inline void LOCK(ptlock_t *l)
{
    uint32_t t;
    __asm__ volatile("amoadd.w.aqrl %0, %2, (%1)" : "=r"(t) : "r"(&l->ticket), "r"(1) : "memory");
    while (l->curr != t) PAUSE();
    __asm__ volatile("fence r,rw" ::: "memory");        /* acquire */
}
static inline int TRYLOCK(ptlock_t *l)
{
    uint64_t tc = l->word;
    uint32_t ticket = (uint32_t)tc;
    if ((uint32_t)(tc >> 32) != ticket) return 0;
    uint64_t nw = (tc & 0xffffffff00000000ULL) | (uint32_t)(ticket + 1);
    return conc_cas64(&l->word, tc, nw) == tc;
}
static inline void UNLOCK(ptlock_t *l)
{
    __asm__ volatile("fence rw,w" ::: "memory");        /* release */
    l->curr = l->curr + 1;
}
static inline int LOCKED(ptlock_t *l) { return l->ticket != l->curr; }
#define WW() __asm__ volatile("fence w,w" ::: "memory")

static node_t *create_node(int64_t k, int64_t value)
{
    node_t *n = (node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->left = NULL; n->right = NULL; n->parent = NULL; n->succ = NULL; n->pred = NULL;
    n->tree_lock.word = 0; n->succ_lock.word = 0;
    n->key = k; n->value = value; n->mark = 0;
    return n;
}

static void initialize_tree(void)
{
    node_t *parent = create_node(MIN_KEY, 0);
    root = create_node(MAX_KEY, 0);
    root->pred = parent;
    root->succ = parent;
    root->parent = parent;
    parent->right = root;
    parent->succ = root;
}

static node_t *bst_search(int64_t k)
{
    node_t *n = root, *child;
    while (1) {
        int64_t curr_key = n->key;
        if (curr_key == k) return n;
        child = curr_key < k ? n->right : n->left;
        if (child == NULL) return n;
        n = child;
    }
}

static int64_t bst_contains(int64_t k)
{
    node_t *n = bst_search(k);
    while (n->key > k) n = n->pred;
    while (n->key < k) n = n->succ;
    if (n->key == k && !n->mark) return n->value;
    return 0;
}

static node_t *choose_parent(node_t *p, node_t *s, node_t *first_cand)
{
    node_t *candidate = (first_cand == p || first_cand == s) ? first_cand : p;
    while (1) {
        LOCK(&candidate->tree_lock);
        if (candidate == p) {
            if (candidate->right == NULL) return candidate;
            UNLOCK(&candidate->tree_lock);
            candidate = s;
        } else {
            if (candidate->left == NULL) return candidate;
            UNLOCK(&candidate->tree_lock);
            candidate = p;
        }
    }
}

static void insert_to_tree(node_t *parent, node_t *new_node)
{
    new_node->parent = parent;
    WW();
    if (parent->key < new_node->key) parent->right = new_node;
    else parent->left = new_node;
    UNLOCK(&parent->tree_lock);
}

static int bst_insert(int64_t k, int64_t v)
{
    while (1) {
        node_t *node = bst_search(k);
        node_t *p = node->key >= k ? node->pred : node;
        /* RO_FAIL */
        node_t *n = node;
        while (n->key > k) n = n->pred;
        while (n->key < k) n = n->succ;
        if (n->key == k && !n->mark) return 0;
        LOCK(&p->succ_lock);
        node_t *s = p->succ;
        if (k > p->key && k <= s->key && !p->mark) {
            if (s->key == k) {
                UNLOCK(&p->succ_lock);
                return 0;
            }
            node_t *new_node = create_node(k, v);
            node_t *parent = choose_parent(p, s, node);
            new_node->succ = s;
            new_node->pred = p;
            new_node->parent = parent;
            WW();                                   /* its fields before it is linked */
            s->pred = new_node;
            p->succ = new_node;
            UNLOCK(&p->succ_lock);
            insert_to_tree(parent, new_node);
            return 1;
        }
        UNLOCK(&p->succ_lock);
    }
}

static node_t *lock_parent(node_t *node)
{
    while (1) {
        node_t *p = node->parent;
        LOCK(&p->tree_lock);
        if (node->parent == p && !p->mark) return p;
        UNLOCK(&p->tree_lock);
    }
}

static int acquire_tree_locks(node_t *n)
{
    while (1) {
        LOCK(&n->tree_lock);
        node_t *left = n->left, *right = n->right;
        if (right == NULL || left == NULL) return 0;
        node_t *s = n->succ;
        int l = 0;
        node_t *parent = NULL;
        node_t *sp = s->parent;
        if (sp != n) {
            parent = sp;
            if (!TRYLOCK(&parent->tree_lock)) {
                UNLOCK(&n->tree_lock);
                continue;
            }
            l = 1;
            if (parent != s->parent || parent->mark) {
                UNLOCK(&n->tree_lock);
                UNLOCK(&parent->tree_lock);
                continue;
            }
        }
        if (!TRYLOCK(&s->tree_lock)) {
            UNLOCK(&n->tree_lock);
            if (l) UNLOCK(&parent->tree_lock);
            continue;
        }
        return 1;
    }
}

static void update_child(node_t *parent, node_t *old_ch, node_t *new_ch)
{
    if (parent->left == old_ch) parent->left = new_ch;
    else parent->right = new_ch;
    if (new_ch != NULL) new_ch->parent = parent;
}

static void remove_from_tree(node_t *n, int has_two_children)
{
    node_t *child, *parent, *s;
    if (!has_two_children) {
        child = n->right == NULL ? n->left : n->right;
        parent = n->parent;
        update_child(parent, n, child);
    } else {
        s = n->succ;
        child = s->right;
        parent = s->parent;
        update_child(parent, s, child);
        s->left = n->left;
        s->right = n->right;
        n->left->parent = s;
        if (n->right != NULL) n->right->parent = s;
        WW();                                       /* s's children before s takes n's place */
        update_child(n->parent, n, s);
        if (parent == n) parent = s;
        else UNLOCK(&s->tree_lock);
        UNLOCK(&parent->tree_lock);
    }
    UNLOCK(&n->parent->tree_lock);
    UNLOCK(&n->tree_lock);
}

static int64_t bst_remove(int64_t k)
{
    while (1) {
        node_t *node = bst_search(k);
        node_t *p = node->key >= k ? node->pred : node;
        /* RO_FAIL, as ASCYLIB has it */
        node_t *n = node;
        while (n->key > k) n = n->pred;
        while (n->key < k) n = n->succ;
        if (n->key != k && !n->mark) return 0;
        LOCK(&p->succ_lock);
        node_t *s = p->succ;
        if (k > p->key && k <= s->key && !p->mark) {
            if (s->key > k) {
                UNLOCK(&p->succ_lock);
                return 0;
            }
            LOCK(&s->succ_lock);
            int has_two_children = acquire_tree_locks(s);
            lock_parent(s);
            s->mark = 1;
            node_t *s_succ = s->succ;
            s_succ->pred = p;
            p->succ = s_succ;
            UNLOCK(&s->succ_lock);
            UNLOCK(&p->succ_lock);
            int64_t v = s->value;
            remove_from_tree(s, has_two_children);
            return v;
        }
        UNLOCK(&p->succ_lock);
    }
}

static long bst_size(node_t *node)
{
    if (node == NULL) return 0;
    long x = (node->key != MAX_KEY && node->key != MIN_KEY) ? 1 : 0;
    return x + bst_size(node->right) + bst_size(node->left);
}

static void set_init(void) { initialize_tree(); }
static int  set_insert(int64_t k) { return bst_insert(k, k + 1); }
static int  set_delete(int64_t k) { return bst_remove(k) != 0; }
static int  set_find(int64_t k)   { return bst_contains(k) != 0; }
static long set_size(void)        { return bst_size(root); }

// At rest: in-order walk of the tree from root equals the succ list from
// the MIN_KEY node; keys in range; parents consistent; nothing marked or
// locked.
static node_t *walk_next;
static int sane(node_t *n, node_t *parent, int64_t lo, int64_t hi)
{
    if (n == NULL) return 1;
    if (n->parent != parent || n->key < lo || n->key > hi) return 0;
    if (n->mark || LOCKED(&n->tree_lock) || LOCKED(&n->succ_lock)) return 0;
    if (!sane(n->left, n, lo, n->key == INT64_MIN ? lo : n->key - 1)) return 0;
    if (walk_next != n) return 0;                   /* in order = the succ list */
    walk_next = n->succ;
    if (n->succ && n->succ != root->parent && n->succ->pred != n) return 0;   /* min's pred unset */
    return sane(n->right, n, n->key == INT64_MAX ? hi : n->key + 1, hi);
}
static int set_sane(void)
{
    node_t *min = root->parent;
    walk_next = min->succ;
    return min->key == MIN_KEY && min->right == root && sane(root, min, MIN_KEY + 1, MAX_KEY)
           && walk_next == min;                    /* root's succ points back at min */
}

int main(void) { as_run(); }
