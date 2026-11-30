/*
 * as_ellen — Ellen, Fatourou, Ruppert and van Breugel's lock-free external
 * binary search tree (ASCYLIB bst-ellen), on NHARTS harts.
 *
 * Keys live in leaves; every internal node has an update word: a pointer
 * to an operation record with two flag bits (clean, iflag, dflag, mark). An
 * insert flags the parent (CAS), swings its child to a new internal node
 * holding the new leaf and a copy of the old one (CAS), and unflags it. A
 * delete flags the grandparent, marks the parent, swings the grandparent's
 * child to the leaf's sibling and unflags. Whoever finds a flag set helps
 * that operation through first, so no hart waits on another.
 *
 * Port: ASCYLIB's bst_ellen.c (bst_search, _find, _insert, _delete, the
 * helpers, bst_cas_child, bst_size) as it is; the update word's load
 * ordered before the child's (fence r,r), which the algorithm needs and x86
 * gives for free; CAS_PTR from LR/SC; nodes and operation records from bump
 * pools, never reused (ASCYLIB's ssmem frees them).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the tree a binary search tree
 * (every leaf between its ancestors' keys), every update word clean.
 *
 * Reference: F. Ellen, P. Fatourou, E. Ruppert and F. van Breugel,
 * "Non-blocking binary search trees", PODC 2010; T. David et al., ASCYLIB,
 * ASPLOS 2015.
 */
#include "as_set.h"

#define STATE_CLEAN 0
#define STATE_DFLAG 1
#define STATE_IFLAG 2
#define STATE_MARK  3
#define INF2 (INT64_MAX)
#define INF1 (INT64_MAX - 1)

typedef struct node_t node_t;
typedef union info_t info_t;
typedef info_t *update_t;

typedef struct { node_t *p; node_t *new_internal; node_t *l; } iinfo_t;
typedef struct { node_t *gp; node_t *p; node_t *l; update_t pupdate; } dinfo_t;
union info_t { iinfo_t iinfo; dinfo_t dinfo; uint8_t padding[64]; };

struct node_t {
    int64_t key;
    int64_t value;
    update_t volatile update;
    node_t *volatile left;
    node_t *volatile right;
    uint8_t leaf;
    uint8_t padding[64 - 41];
} __attribute__((aligned(64)));

typedef struct {
    node_t *gp, *p, *l;
    update_t pupdate, gpupdate;
    uint8_t pad[24];
} search_result_t;

// An insert takes two nodes and a record a try, a delete a record: room
// for several tries an operation.
DEFINE_POOL(nodes, node_t, 3 * AS_POOL_NODES);
DEFINE_POOL(infos, info_t, 3 * AS_POOL_NODES);
static node_t *root;
static search_result_t last_result[NHARTS] __attribute__((aligned(64)));

static inline uint64_t GETFLAG(update_t ptr) { return ((uint64_t)ptr) & 3; }
static inline update_t FLAG(info_t *ptr, uint64_t flag) { return (update_t)((((uint64_t)ptr) & ~3ULL) | flag); }
static inline info_t *UNFLAG(update_t ptr) { return (info_t *)(((uint64_t)ptr) & ~3ULL); }
#define CAS_UPD(a, o, n) ((update_t)conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)))
#define RR() __asm__ volatile("fence r,r" ::: "memory")

static node_t *create_node(int64_t key, int64_t value, uint8_t is_leaf)
{
    node_t *n = (node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->leaf = is_leaf; n->key = key; n->value = value;
    n->update = NULL; n->right = NULL; n->left = NULL;
    return n;
}

static void bst_initialize(void)
{
    root = create_node(INF2, 0, 0);
    node_t *i1 = create_node(INF1, 0, 1);
    node_t *i2 = create_node(INF2, 0, 1);
    root->left = i1;
    root->right = i2;
}

static search_result_t *bst_search(int64_t key)
{
    search_result_t res = {0};
    res.l = root;
    while (!res.l->leaf) {
        res.gp = res.p;
        res.p = res.l;
        res.gpupdate = res.pupdate;
        res.pupdate = res.p->update;
        RR();                                   /* the update word before the child */
        if (key < res.l->key) res.l = res.p->left;
        else res.l = res.p->right;
    }
    search_result_t *r = &last_result[hartid()];
    r->gp = res.gp; r->p = res.p; r->l = res.l;
    r->gpupdate = res.gpupdate; r->pupdate = res.pupdate;
    return r;
}

static node_t *bst_find(int64_t key)
{
    search_result_t *result = bst_search(key);
    return result->l->key == key ? result->l : NULL;
}

static info_t *create_iinfo_t(node_t *p, node_t *ni, node_t *l)
{
    info_t *i = (info_t *)pool_alloc(&infos);
    if (!i) cosim_fail(__LINE__);
    i->iinfo.p = p; i->iinfo.new_internal = ni; i->iinfo.l = l;
    __asm__ volatile("fence rw,rw" ::: "memory");     /* ASCYLIB's MEM_BARRIER */
    return i;
}

static info_t *create_dinfo_t(node_t *gp, node_t *p, node_t *l, update_t u)
{
    info_t *i = (info_t *)pool_alloc(&infos);
    if (!i) cosim_fail(__LINE__);
    i->dinfo.gp = gp; i->dinfo.p = p; i->dinfo.l = l; i->dinfo.pupdate = u;
    __asm__ volatile("fence rw,rw" ::: "memory");
    return i;
}

static int bst_cas_child(node_t *parent, node_t *old, node_t *new_)
{
    if (new_->key < parent->key) return CAS_PTR(&parent->left, old, new_) == old;
    else return CAS_PTR(&parent->right, old, new_) == old;
}

static void bst_help(update_t u);

static void bst_help_insert(info_t *op)
{
    (void)bst_cas_child(op->iinfo.p, op->iinfo.l, op->iinfo.new_internal);
    (void)CAS_UPD(&op->iinfo.p->update, FLAG(op, STATE_IFLAG), FLAG(op, STATE_CLEAN));
}

static void bst_help_marked(info_t *op)
{
    node_t *other;
    if (op->dinfo.p->right == op->dinfo.l) other = op->dinfo.p->left;
    else other = op->dinfo.p->right;
    (void)bst_cas_child(op->dinfo.gp, op->dinfo.p, other);
    (void)CAS_UPD(&op->dinfo.gp->update, FLAG(op, STATE_DFLAG), FLAG(op, STATE_CLEAN));
}

static int bst_help_delete(info_t *op)
{
    update_t result = CAS_UPD(&op->dinfo.p->update, op->dinfo.pupdate, FLAG(op, STATE_MARK));
    if (result == op->dinfo.pupdate || result == FLAG(op, STATE_MARK)) {
        bst_help_marked(op);
        return 1;
    } else {
        bst_help(result);
        (void)CAS_UPD(&op->dinfo.gp->update, FLAG(op, STATE_DFLAG), FLAG(op, STATE_CLEAN));
        return 0;
    }
}

static void bst_help(update_t u)
{
    if (GETFLAG(u) == STATE_IFLAG) bst_help_insert(UNFLAG(u));
    else if (GETFLAG(u) == STATE_MARK) bst_help_marked(UNFLAG(u));
    else if (GETFLAG(u) == STATE_DFLAG) (void)bst_help_delete(UNFLAG(u));
}

static int bst_insert(int64_t key, int64_t value)
{
    node_t *new_internal, *new_sibling, *new_node = NULL;
    update_t result;
    info_t *op;
    search_result_t *search_result;
    while (1) {
        search_result = bst_search(key);
        if (search_result->l->key == key) return 0;
        if (GETFLAG(search_result->pupdate) != STATE_CLEAN) {
            bst_help(search_result->pupdate);
        } else {
            if (new_node == NULL) new_node = create_node(key, value, 1);
            new_sibling = create_node(search_result->l->key, search_result->l->value, 1);
            new_internal = create_node(key > search_result->l->key ? key : search_result->l->key, 0, 0);
            if (new_node->key < new_sibling->key) {
                new_internal->left = new_node;
                new_internal->right = new_sibling;
            } else {
                new_internal->left = new_sibling;
                new_internal->right = new_node;
            }
            op = create_iinfo_t(search_result->p, new_internal, search_result->l);
            result = CAS_UPD(&search_result->p->update, search_result->pupdate, FLAG(op, STATE_IFLAG));
            if (result == search_result->pupdate) {
                bst_help_insert(op);
                return 1;
            } else {
                bst_help(result);
            }
        }
    }
}

static int64_t bst_delete(int64_t key)
{
    update_t result;
    info_t *op;
    int64_t found_value;
    search_result_t *search_result;
    while (1) {
        search_result = bst_search(key);
        if (search_result->l->key != key) return 0;
        found_value = search_result->l->value;
        if (GETFLAG(search_result->gpupdate) != STATE_CLEAN) {
            bst_help(search_result->gpupdate);
        } else if (GETFLAG(search_result->pupdate) != STATE_CLEAN) {
            bst_help(search_result->pupdate);
        } else {
            op = create_dinfo_t(search_result->gp, search_result->p, search_result->l, search_result->pupdate);
            result = CAS_UPD(&search_result->gp->update, search_result->gpupdate, FLAG(op, STATE_DFLAG));
            if (result == search_result->gpupdate) {
                if (bst_help_delete(op)) return found_value;
            } else {
                bst_help(result);
            }
        }
    }
}

static long bst_size_rec(node_t *node)
{
    if (!node->leaf) return bst_size_rec(node->right) + bst_size_rec(node->left);
    return 1;
}

static void set_init(void) { bst_initialize(); }
static int  set_insert(int64_t k) { return bst_insert(k, k + 1); }
static int  set_delete(int64_t k) { return bst_delete(k) != 0; }
static int  set_find(int64_t k)   { return bst_find(k) != NULL; }
static long set_size(void)        { return bst_size_rec(root) - 2; }

// At rest: left subtree keys < node key <= right subtree keys, internal
// nodes with two children and a clean update word.
static int sane(node_t *n, int64_t lo, int64_t hi)
{
    if (n->key < lo || n->key > hi) return 0;
    if (n->leaf) return 1;
    if (GETFLAG(n->update) != STATE_CLEAN || !n->left || !n->right) return 0;
    return sane(n->left, lo, n->key - 1) && sane(n->right, n->key, hi);
}
static int set_sane(void) { return sane(root, INT64_MIN, INT64_MAX); }

int main(void) { as_run(); }
