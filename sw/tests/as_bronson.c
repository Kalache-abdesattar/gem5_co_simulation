/*
 * as_bronson — Bronson, Casper, Chafi and Olukotun's optimistic AVL tree
 * (ASCYLIB bst-bronson), on NHARTS harts.
 *
 * A partially external, relaxed-balance AVL tree. Every node has a version
 * and a lock. A search takes no lock: it reads a node's version, then its
 * child, then checks the version again, and retries from the parent when it
 * changed — hand-over-hand optimistic validation. A rotation marks the node
 * that moves down as shrinking (an odd version) while it relinks, so a
 * search below it waits or retries. An insert locks the parent and links a
 * leaf; a delete of a node with two children only clears its value (it
 * stays as a routing node), otherwise it locks the parent and the node and
 * splices the node out. Each update then walks up, fixing heights and
 * rotating under the locks of the parent, the node and the child (and
 * grandchild) involved, always taken top down.
 *
 * Port: ASCYLIB's bst_bronson_java.c (bst_contains, attempt_get,
 * update_under_root, attempt_update, attempt_node_update,
 * attempt_unlink_nl, node_conditon, fix_height_nl, fix_height_and_rebalance,
 * rebalance_nl and the rotations, bst_size) as it is; ASCYLIB's default TAS
 * lock (a CAS loop, the CAS from LR/SC, a full barrier) and a release fence
 * on unlock; every read of a version fenced on both sides (fence r,r), so a
 * search's child loads stay between its version loads; a rotation's
 * begin-change before its relinking and that before its end-change, an
 * unlink's relinking before its unlinked version, a new node's fields before
 * it is linked (fence w,w; ASCYLIB fences new_node only on Tilera), which
 * x86 gives for free; keys k + 1; values (k + 1) << 2, as FOUND, NOT_FOUND
 * and RETRY share their range; 64-byte nodes from a bump pool, never reused
 * (ASCYLIB's ssmem frees them).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the tree a binary search tree
 * with consistent parent pointers, no reachable node shrinking, unlinked or
 * locked, and every value its key's.
 *
 * Reference: N. G. Bronson, J. Casper, H. Chafi and K. Olukotun, "A
 * practical concurrent binary search tree", PPoPP 2010; T. David et al.,
 * ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define FOUND 1
#define NOT_FOUND 2
#define RETRY 3

#define UPDATE_IF_PRESENT 1
#define UPDATE_IF_ABSENT 2

#define UNLINKED_OVL 2

#define TRUE 1
#define FALSE 0

#define UNLINK_REQUIRED -1
#define REBALANCE_REQUIRED -2
#define NOTHING_REQUIRED -3

#define SPIN_COUNT 100                  /* wait_until_not_changing */

typedef int64_t skey_t;
typedef int64_t sval_t;
typedef uint8_t bool_t;
typedef uint8_t function_t;
typedef volatile uint32_t ptlock_t;

typedef union node_t node_t;
union node_t {
    struct {
        volatile int height;
        volatile skey_t key;
        volatile sval_t value;
        volatile uint64_t version;
        volatile node_t *parent;
        volatile node_t *left;
        volatile node_t *right;
        ptlock_t lock;
    };
    char padding[64];
} __attribute__((aligned(64)));
_Static_assert(sizeof(node_t) == 64, "sizeof(node_t) == 64");

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
static volatile node_t *root;

#define RR() __asm__ volatile("fence r,r" ::: "memory")
#define WW() __asm__ volatile("fence w,w" ::: "memory")
#define MEM_BARRIER __asm__ volatile("fence rw,rw" ::: "memory")

// ASCYLIB's default lock (lock_if.h, TAS): spin on the CAS itself, pausing
// between tries.
static inline void PAUSE(void) { for (int i = 0; i < 16; i++) __asm__ volatile("nop"); }
static inline void LOCK(ptlock_t *l) { while (conc_cas32(l, 0, 1) == 1) PAUSE(); }
static inline void UNLOCK(ptlock_t *l)
{
    __asm__ volatile("fence rw,w" ::: "memory");
    *l = 0;
}

// A version's read, ordered after what was read before it and before what is
// read after it: OPTIK_READ and its re-check in one.
static inline uint64_t VER(volatile node_t *n)
{
    RR();
    uint64_t v = n->version;
    RR();
    return v;
}

static inline int max(int a, int b) { return a > b ? a : b; }
static inline volatile node_t *CHILD(volatile node_t *parent, bool_t is_right) { return is_right ? parent->right : parent->left; }
static inline uint64_t BEGIN_CHANGE(uint64_t ovl) { return ovl | 1; }
static inline uint64_t END_CHANGE(uint64_t ovl) { return (ovl | 3) + 1; }
static inline int HEIGHT(volatile node_t *node) { return node == NULL ? 0 : node->height; }
static inline bool_t IS_SHRINKING(uint64_t ovl) { return (ovl & 1) != 0; }
static inline bool_t IS_UNLINKED(uint64_t ovl) { return (ovl & 2) != 0; }
static inline bool_t IS_SHRINKING_OR_UNLINKED(uint64_t ovl) { return (ovl & 3) != 0; }
static inline bool_t SHOULD_UPDATE(function_t func, sval_t prev) { return func == UPDATE_IF_ABSENT ? prev == 0 : prev != 0; }
static inline sval_t UPDATE_RESULT(function_t func, sval_t prev) { return func == UPDATE_IF_ABSENT ? NOT_FOUND : prev; }
static inline sval_t NO_UPDATE_RESULT(function_t func, sval_t prev) { return func == UPDATE_IF_ABSENT ? prev : NOT_FOUND; }

static volatile node_t *fix_height_nl(volatile node_t *node);
static void fix_height_and_rebalance(volatile node_t *node);
static volatile node_t *rebalance_to_left_nl(volatile node_t *n_parent, volatile node_t *n, volatile node_t *nr, int hl0);

static volatile node_t *new_node(int height, skey_t key, uint64_t version, sval_t value,
                                 volatile node_t *parent, volatile node_t *left, volatile node_t *right)
{
    volatile node_t *node = (volatile node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->height = height;
    node->key = key;
    node->version = version;
    node->value = value;
    node->parent = parent;
    node->left = left;
    node->right = right;
    node->lock = 0;
    WW();                                           /* its fields before it is linked */
    return node;
}

static void wait_until_not_changing(volatile node_t *node)
{
    uint64_t version = VER(node);
    if (IS_SHRINKING(version)) {
        for (int i = 0; i < SPIN_COUNT; ++i)
            if (version != VER(node)) return;
        MEM_BARRIER;
    }
}

static sval_t attempt_get(skey_t k, volatile node_t *node, bool_t is_right, uint64_t node_v)
{
    while (TRUE) {
        volatile node_t *child = CHILD(node, is_right);
        if (child == NULL) {
            if (VER(node) != node_v) return RETRY;
            return NOT_FOUND;
        } else {
            int child_cmp = (int)(k - child->key);
            if (child_cmp == 0) return child->value ? child->value : NOT_FOUND;
            uint64_t child_ovl = VER(child);
            if (IS_SHRINKING_OR_UNLINKED(child_ovl)) {
                wait_until_not_changing(child);
                if (VER(node) != node_v) return RETRY;
            } else if (child != CHILD(node, is_right)) {
                if (VER(node) != node_v) return RETRY;
            } else {
                if (VER(node) != node_v) return RETRY;
                sval_t result = attempt_get(k, child, (child_cmp < 0 ? FALSE : TRUE), child_ovl);
                if (result != RETRY) return result;
            }
        }
    }
}

static sval_t bst_contains(skey_t key)
{
    while (TRUE) {
        volatile node_t *right = root->right;
        if (right == NULL) {
            return FALSE;
        } else {
            int right_cmp = (int)(key - right->key);
            if (right_cmp == 0) return right->value;
            uint64_t ovl = VER(right);
            if (IS_SHRINKING_OR_UNLINKED(ovl)) {
                wait_until_not_changing(right);
            } else if (right == root->right) {
                sval_t vo = attempt_get(key, right, (right_cmp < 0 ? FALSE : TRUE), ovl);
                if (vo != RETRY) return vo != NOT_FOUND ? vo : 0;
            }
        }
    }
}

static void set_child(volatile node_t *parent, volatile node_t *child, bool_t is_right)
{
    if (is_right) parent->right = child;
    else parent->left = child;
}

static bool_t attempt_insert_into_empty(skey_t key, sval_t value, volatile node_t *holder)
{
    ptlock_t *holder_lock = &holder->lock;
    LOCK(holder_lock);
    if (holder->right == NULL) {
        holder->right = new_node(1, key, 0, value, holder, NULL, NULL);
        holder->height = 2;
        UNLOCK(holder_lock);
        return TRUE;
    } else {
        UNLOCK(holder_lock);
        return FALSE;
    }
}

static bool_t attempt_unlink_nl(volatile node_t *parent, volatile node_t *node)
{
    volatile node_t *parent_l = parent->left;
    volatile node_t *parent_r = parent->right;
    if (parent_l != node && parent_r != node) return FALSE;
    volatile node_t *left = node->left;
    volatile node_t *right = node->right;
    if (left != NULL && right != NULL) return FALSE;
    volatile node_t *splice = (left != NULL) ? left : right;
    if (parent_l == node) parent->left = splice;
    else parent->right = splice;
    if (splice != NULL) splice->parent = parent;
    WW();                                           /* the relinking before the version */
    node->version = UNLINKED_OVL;
    node->value = 0;
    return TRUE;
}

static sval_t attempt_node_update(function_t func, sval_t new_value, volatile node_t *parent, volatile node_t *node)
{
    if (new_value == 0) {
        if (node->value == 0) return NOT_FOUND;
    }
    if (new_value == 0 && (node->left == NULL || node->right == NULL)) {
        sval_t prev;
        volatile node_t *damaged;
        {
            ptlock_t *parent_lock = &parent->lock;
            LOCK(parent_lock);
            if (IS_UNLINKED(parent->version) || node->parent != parent) {
                UNLOCK(parent_lock);
                return RETRY;
            }
            {
                ptlock_t *node_lock = &node->lock;
                LOCK(node_lock);
                prev = node->value;
                if (!SHOULD_UPDATE(func, prev)) {
                    UNLOCK(node_lock);
                    UNLOCK(parent_lock);
                    return NO_UPDATE_RESULT(func, prev);
                }
                if (prev == 0) {
                    UNLOCK(node_lock);
                    UNLOCK(parent_lock);
                    return UPDATE_RESULT(func, prev);
                }
                if (!attempt_unlink_nl(parent, node)) {
                    UNLOCK(node_lock);
                    UNLOCK(parent_lock);
                    return RETRY;
                }
                UNLOCK(node_lock);
            }
            damaged = fix_height_nl(parent);
            UNLOCK(parent_lock);
        }
        fix_height_and_rebalance(damaged);
        return UPDATE_RESULT(func, prev);
    } else {
        ptlock_t *node_lock = &node->lock;
        LOCK(node_lock);
        if (IS_UNLINKED(node->version)) {
            UNLOCK(node_lock);
            return RETRY;
        }
        sval_t prev = node->value;
        if (!SHOULD_UPDATE(func, prev)) {
            UNLOCK(node_lock);
            return NO_UPDATE_RESULT(func, prev);
        }
        if (new_value == 0 && (node->left == NULL || node->right == NULL)) {
            UNLOCK(node_lock);
            return RETRY;
        }
        node->value = new_value;
        UNLOCK(node_lock);
        return UPDATE_RESULT(func, prev);
    }
}

static sval_t attempt_update(skey_t key, function_t func, sval_t new_value, volatile node_t *parent,
                             volatile node_t *node, uint64_t node_v)
{
    int cmp = (int)(key - node->key);
    if (cmp == 0) return attempt_node_update(func, new_value, parent, node);
    bool_t is_right = cmp < 0 ? FALSE : TRUE;
    while (TRUE) {
        volatile node_t *child = CHILD(node, is_right);
        if (VER(node) != node_v) return RETRY;
        if (child == NULL) {
            if (new_value == 0) {
                return NOT_FOUND;
            } else {
                bool_t success;
                volatile node_t *damaged;
                {
                    ptlock_t *node_lock = &node->lock;
                    LOCK(node_lock);
                    if (node->version != node_v) {
                        UNLOCK(node_lock);
                        return RETRY;
                    }
                    if (CHILD(node, is_right) != NULL) {
                        success = FALSE;
                        damaged = NULL;
                    } else {
                        if (!SHOULD_UPDATE(func, 0)) {
                            UNLOCK(node_lock);
                            return NO_UPDATE_RESULT(func, 0);
                        }
                        volatile node_t *new_child = new_node(1, key, 0, new_value, node, NULL, NULL);
                        set_child(node, new_child, is_right);
                        success = TRUE;
                        damaged = fix_height_nl(node);
                    }
                    UNLOCK(node_lock);
                }
                if (success) {
                    fix_height_and_rebalance(damaged);
                    return UPDATE_RESULT(func, 0);
                }
            }
        } else {
            uint64_t child_v = VER(child);
            if (IS_SHRINKING_OR_UNLINKED(child_v)) {
                wait_until_not_changing(child);
            } else if (child != CHILD(node, is_right)) {
                /* retry */
            } else {
                if (VER(node) != node_v) return RETRY;
                sval_t vo = attempt_update(key, func, new_value, node, child, child_v);
                if (vo != RETRY) return vo == NOT_FOUND ? 0 : vo;
            }
        }
    }
}

static sval_t update_under_root(skey_t key, function_t func, sval_t new_value, volatile node_t *holder)
{
    while (TRUE) {
        volatile node_t *right = holder->right;
        if (right == NULL) {
            if (!SHOULD_UPDATE(func, 0)) return NO_UPDATE_RESULT(func, 0);
            if (new_value == 0 || attempt_insert_into_empty(key, new_value, holder))
                return UPDATE_RESULT(func, 0);
        } else {
            uint64_t ovl = VER(right);
            if (IS_SHRINKING_OR_UNLINKED(ovl)) {
                wait_until_not_changing(right);
            } else if (right == holder->right) {
                sval_t vo = attempt_update(key, func, new_value, holder, right, ovl);
                if (vo != RETRY) return vo == NOT_FOUND ? 0 : vo;
            }
        }
    }
}

static bool_t bst_add(skey_t key, sval_t v)
{
    sval_t res = update_under_root(key, UPDATE_IF_ABSENT, v, root);
    return res == NOT_FOUND || res == 0;
}

static sval_t bst_remove(skey_t key)
{
    sval_t res = update_under_root(key, UPDATE_IF_PRESENT, 0, root);
    return res == NOT_FOUND ? 0 : res;
}

/*** rebalancing ***/

static int node_conditon(volatile node_t *node)
{
    volatile node_t *nl = node->left;
    volatile node_t *nr = node->right;
    if ((nl == NULL || nr == NULL) && node->value == 0) return UNLINK_REQUIRED;
    int hn = node->height;
    int hl0 = HEIGHT(nl);
    int hr0 = HEIGHT(nr);
    int hnrepl = 1 + max(hl0, hr0);
    int bal = hl0 - hr0;
    if (bal < -1 || bal > 1) return REBALANCE_REQUIRED;
    return hn != hnrepl ? hnrepl : NOTHING_REQUIRED;
}

static volatile node_t *fix_height_nl(volatile node_t *node)
{
    int c = node_conditon(node);
    switch (c) {
    case REBALANCE_REQUIRED:
    case UNLINK_REQUIRED:
        return node;
    case NOTHING_REQUIRED:
        return NULL;
    default:
        node->height = c;
        return node->parent;
    }
}

static volatile node_t *rotate_right_nl(volatile node_t *n_parent, volatile node_t *n, volatile node_t *nl,
                                        int hr, int hll, volatile node_t *nlr, int hlr)
{
    uint64_t node_ovl = n->version;
    volatile node_t *npl = n_parent->left;
    n->version = BEGIN_CHANGE(node_ovl);
    WW();
    n->left = nlr;
    if (nlr != NULL) nlr->parent = n;
    nl->right = n;
    n->parent = nl;
    if (npl == n) n_parent->left = nl;
    else n_parent->right = nl;
    nl->parent = n_parent;
    int hnrepl = 1 + max(hlr, hr);
    n->height = hnrepl;
    nl->height = 1 + max(hll, hnrepl);
    WW();
    n->version = END_CHANGE(node_ovl);
    int baln = hlr - hr;
    if (baln < -1 || baln > 1) return n;
    if ((nlr == NULL || hr == 0) && n->value == 0) return n;
    int ball = hll - hnrepl;
    if (ball < -1 || ball > 1) return nl;
    if (hll == 0 && nl->value == 0) return nl;
    return fix_height_nl(n_parent);
}

static volatile node_t *rotate_left_nl(volatile node_t *n_parent, volatile node_t *n, int hl,
                                       volatile node_t *nr, volatile node_t *nrl, int hrl, int hrr)
{
    uint64_t node_ovl = n->version;
    volatile node_t *npl = n_parent->left;
    n->version = BEGIN_CHANGE(node_ovl);
    WW();
    n->right = nrl;
    if (nrl != NULL) nrl->parent = n;
    nr->left = n;
    n->parent = nr;
    if (npl == n) n_parent->left = nr;
    else n_parent->right = nr;
    nr->parent = n_parent;
    int hnrepl = 1 + max(hl, hrl);
    n->height = hnrepl;
    nr->height = 1 + max(hnrepl, hrr);
    WW();
    n->version = END_CHANGE(node_ovl);
    int baln = hrl - hl;
    if (baln < -1 || baln > 1) return n;
    if ((nrl == NULL || hl == 0) && n->value == 0) return n;
    int balr = hrr - hnrepl;
    if (balr < -1 || balr > 1) return nr;
    if (hrr == 0 && nr->value == 0) return nr;
    return fix_height_nl(n_parent);
}

static volatile node_t *rotate_right_over_left_nl(volatile node_t *n_parent, volatile node_t *n, volatile node_t *nl,
                                                  int hr, int hll, volatile node_t *nlr, int hlrl)
{
    uint64_t node_ovl = n->version;
    uint64_t left_ovl = nl->version;
    volatile node_t *npl = n_parent->left;
    volatile node_t *nlrl = nlr->left;
    volatile node_t *nlrr = nlr->right;
    int hlrr = HEIGHT(nlrr);
    n->version = BEGIN_CHANGE(node_ovl);
    nl->version = BEGIN_CHANGE(left_ovl);
    WW();
    n->left = nlrr;
    if (nlrr != NULL) nlrr->parent = n;
    nl->right = nlrl;
    if (nlrl != NULL) nlrl->parent = nl;
    nlr->left = nl;
    nl->parent = nlr;
    nlr->right = n;
    n->parent = nlr;
    if (npl == n) n_parent->left = nlr;
    else n_parent->right = nlr;
    nlr->parent = n_parent;
    int hnrepl = 1 + max(hlrr, hr);
    n->height = hnrepl;
    int hlrepl = 1 + max(hll, hlrl);
    nl->height = hlrepl;
    nlr->height = 1 + max(hlrepl, hnrepl);
    WW();
    n->version = END_CHANGE(node_ovl);
    nl->version = END_CHANGE(left_ovl);
    int baln = hlrr - hr;
    if (baln < -1 || baln > 1) return n;
    if ((nlrr == NULL || hr == 0) && n->value == 0) return n;
    int ballr = hlrepl - hnrepl;
    if (ballr < -1 || ballr > 1) return nlr;
    return fix_height_nl(n_parent);
}

static volatile node_t *rotate_left_over_right_nl(volatile node_t *n_parent, volatile node_t *n, int hl,
                                                  volatile node_t *nr, volatile node_t *nrl, int hrr, int hrlr)
{
    uint64_t node_ovl = n->version;
    uint64_t right_ovl = nr->version;
    n->version = BEGIN_CHANGE(node_ovl);
    nr->version = BEGIN_CHANGE(right_ovl);
    WW();
    volatile node_t *npl = n_parent->left;
    volatile node_t *nrll = nrl->left;
    volatile node_t *nrlr = nrl->right;
    int hrll = HEIGHT(nrll);
    n->right = nrll;
    if (nrll != NULL) nrll->parent = n;
    nr->left = nrlr;
    if (nrlr != NULL) nrlr->parent = nr;
    nrl->right = nr;
    nr->parent = nrl;
    nrl->left = n;
    n->parent = nrl;
    if (npl == n) n_parent->left = nrl;
    else n_parent->right = nrl;
    nrl->parent = n_parent;
    int hnrepl = 1 + max(hl, hrll);
    n->height = hnrepl;
    int hrrepl = 1 + max(hrlr, hrr);
    nr->height = hrrepl;
    nrl->height = 1 + max(hnrepl, hrrepl);
    WW();
    n->version = END_CHANGE(node_ovl);
    nr->version = END_CHANGE(right_ovl);
    int baln = hrll - hl;
    if (baln < -1 || baln > 1) return n;
    if ((nrll == NULL || hl == 0) && n->value == 0) return n;
    int balrl = hrrepl - hnrepl;
    if (balrl < -1 || balrl > 1) return nrl;
    return fix_height_nl(n_parent);
}

static volatile node_t *rebalance_to_right_nl(volatile node_t *n_parent, volatile node_t *n, volatile node_t *nl, int hr0)
{
    ptlock_t *nl_lock = &nl->lock;
    LOCK(nl_lock);
    int hl = nl->height;
    if (hl - hr0 <= 1) {
        UNLOCK(nl_lock);
        return n;
    } else {
        volatile node_t *nlr = nl->right;
        int hll0 = HEIGHT(nl->left);
        int hlr0 = HEIGHT(nlr);
        if (hll0 >= hlr0) {
            volatile node_t *res = rotate_right_nl(n_parent, n, nl, hr0, hll0, nlr, hlr0);
            UNLOCK(nl_lock);
            return res;
        } else {
            {
                ptlock_t *nlr_lock = &nlr->lock;
                LOCK(nlr_lock);
                int hlr = nlr->height;
                if (hll0 >= hlr) {
                    volatile node_t *res = rotate_right_nl(n_parent, n, nl, hr0, hll0, nlr, hlr);
                    UNLOCK(nlr_lock);
                    UNLOCK(nl_lock);
                    return res;
                } else {
                    int hlrl = HEIGHT(nlr->left);
                    int b = hll0 - hlrl;
                    if (b >= -1 && b <= 1 && !((hll0 == 0 || hlrl == 0) && nl->value == 0)) {
                        volatile node_t *res = rotate_right_over_left_nl(n_parent, n, nl, hr0, hll0, nlr, hlrl);
                        UNLOCK(nlr_lock);
                        UNLOCK(nl_lock);
                        return res;
                    }
                }
                UNLOCK(nlr_lock);
            }
            volatile node_t *res = rebalance_to_left_nl(n, nl, nlr, hll0);
            UNLOCK(nl_lock);
            return res;
        }
    }
}

static volatile node_t *rebalance_to_left_nl(volatile node_t *n_parent, volatile node_t *n, volatile node_t *nr, int hl0)
{
    ptlock_t *nr_lock = &nr->lock;
    LOCK(nr_lock);
    int hr = nr->height;
    if (hl0 - hr >= -1) {
        UNLOCK(nr_lock);
        return n;
    } else {
        volatile node_t *nrl = nr->left;
        int hrl0 = HEIGHT(nrl);
        int hrr0 = HEIGHT(nr->right);
        if (hrr0 >= hrl0) {
            volatile node_t *res = rotate_left_nl(n_parent, n, hl0, nr, nrl, hrl0, hrr0);
            UNLOCK(nr_lock);
            return res;
        } else {
            {
                ptlock_t *nrl_lock = &nrl->lock;
                LOCK(nrl_lock);
                int hrl = nrl->height;
                if (hrr0 >= hrl) {
                    volatile node_t *res = rotate_left_nl(n_parent, n, hl0, nr, nrl, hrl, hrr0);
                    UNLOCK(nrl_lock);
                    UNLOCK(nr_lock);
                    return res;
                } else {
                    int hrlr = HEIGHT(nrl->right);
                    int b = hrr0 - hrlr;
                    if (b >= -1 && b <= 1 && !((hrr0 == 0 || hrlr == 0) && nr->value == 0)) {
                        volatile node_t *res = rotate_left_over_right_nl(n_parent, n, hl0, nr, nrl, hrr0, hrlr);
                        UNLOCK(nrl_lock);
                        UNLOCK(nr_lock);
                        return res;
                    }
                }
                UNLOCK(nrl_lock);
            }
            volatile node_t *res = rebalance_to_right_nl(n, nr, nrl, hrr0);
            UNLOCK(nr_lock);
            return res;
        }
    }
}

static volatile node_t *rebalance_nl(volatile node_t *n_parent, volatile node_t *n)
{
    volatile node_t *nl = n->left;
    volatile node_t *nr = n->right;
    if ((nl == NULL || nr == NULL) && n->value == 0) {
        if (attempt_unlink_nl(n_parent, n)) return fix_height_nl(n_parent);
        else return n;
    }
    int hn = n->height;
    int hl0 = HEIGHT(nl);
    int hr0 = HEIGHT(nr);
    int hnrepl = 1 + max(hl0, hr0);
    int bal = hl0 - hr0;
    if (bal > 1) {
        return rebalance_to_right_nl(n_parent, n, nl, hr0);
    } else if (bal < -1) {
        return rebalance_to_left_nl(n_parent, n, nr, hl0);
    } else if (hnrepl != hn) {
        n->height = hnrepl;
        return fix_height_nl(n_parent);
    } else {
        return NULL;
    }
}

static void fix_height_and_rebalance(volatile node_t *node)
{
    while (node != NULL && node->parent != NULL) {
        int condition = node_conditon(node);
        if (condition == NOTHING_REQUIRED || IS_UNLINKED(node->version)) return;
        if (condition != UNLINK_REQUIRED && condition != REBALANCE_REQUIRED) {
            ptlock_t *node_lock = &node->lock;
            LOCK(node_lock);
            node = fix_height_nl(node);
            UNLOCK(node_lock);
        } else {
            volatile node_t *n_parent = node->parent;
            ptlock_t *n_parent_lock = &n_parent->lock;
            LOCK(n_parent_lock);
            if (!IS_UNLINKED(n_parent->version) && node->parent == n_parent) {
                ptlock_t *node_lock = &node->lock;
                LOCK(node_lock);
                node = rebalance_nl(n_parent, node);
                UNLOCK(node_lock);
            }
            UNLOCK(n_parent_lock);
        }
    }
}

static uint64_t bst_size(volatile node_t *node)
{
    if (node == NULL || node->version == UNLINKED_OVL) return 0;
    else if (node->value == 0) return bst_size(node->left) + bst_size(node->right);
    else return 1 + bst_size(node->left) + bst_size(node->right);
}

static void set_init(void) { root = new_node(0, 0, 0, 0, NULL, NULL, NULL); }
static int  set_insert(int64_t k) { return bst_add(k + 1, (k + 1) << 2); }
static int  set_delete(int64_t k) { return bst_remove(k + 1) != 0; }
static int  set_find(int64_t k)   { return bst_contains(k + 1) != 0; }
static long set_size(void)        { return (long)bst_size(root); }

// At rest: keys in order, parents consistent, nothing shrinking, unlinked or
// locked, every value its key's (routing nodes hold 0).
static int sane(volatile node_t *n, volatile node_t *parent, int64_t lo, int64_t hi)
{
    if (n == NULL) return 1;
    if (n->parent != parent || n->key < lo || n->key > hi) return 0;
    if (IS_SHRINKING_OR_UNLINKED(n->version) || n->lock) return 0;
    if (n->value != 0 && n->value != (n->key << 2)) return 0;
    return sane(n->left, n, lo, n->key - 1) && sane(n->right, n, n->key + 1, hi);
}
static int set_sane(void) { return !root->lock && sane(root->right, root, 1, AS_KEYS); }

int main(void) { as_run(); }
