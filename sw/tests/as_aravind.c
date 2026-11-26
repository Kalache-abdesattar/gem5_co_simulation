/*
 * as_aravind — Natarajan and Mittal's lock-free external binary search tree
 * (ASCYLIB bst-aravind), on NHARTS harts.
 *
 * Keys live in leaves; an insert swings one child pointer to a new internal
 * node by CAS. A delete flags the edge to its leaf, then tags the edge to
 * the sibling and swings the ancestor's edge past both: two bits in every
 * child pointer, set and read by CAS from every hart.
 *
 * Port: ASCYLIB's bst-aravind.c (bst_seek, bst_search, bst_insert,
 * bst_remove, bst_cleanup, bst_size) and its flag helpers as they are, the
 * seek record a line per hart (ASCYLIB's is thread-local); CAS_PTR from
 * LR/SC; nodes from a bump pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; the size by ASCYLIB's bst_size.
 *
 * Reference: A. Natarajan, N. Mittal, "Fast concurrent lock-free binary
 * search trees", PPoPP 2014; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define KEY_MAX 0x7ffffffd
#define INF2 (KEY_MAX + 2)
#define INF1 (KEY_MAX + 1)
#define INF0 (KEY_MAX)
#define TRUE 1
#define FALSE 0
typedef uint8_t bool_t;
typedef int64_t skey_t;
typedef int64_t sval_t;

typedef struct node_t node_t;
struct node_t {
    skey_t key;
    sval_t value;
    volatile node_t *right;
    volatile node_t *left;
    uint8_t padding[32];
} __attribute__((aligned(64)));

typedef struct {
    node_t *ancestor, *successor, *parent, *leaf;
    uint8_t padding[32];
} __attribute__((aligned(64))) seek_record_t;

DEFINE_POOL(nodes, node_t, 2 * AS_POOL_NODES + 8);
static seek_record_t seek_records[NHARTS];
static node_t *root;

static inline uint64_t GETFLAG(volatile node_t *ptr) { return ((uint64_t)ptr) & 1; }
static inline uint64_t GETTAG(volatile node_t *ptr)  { return ((uint64_t)ptr) & 2; }
static inline uint64_t FLAG(node_t *ptr)  { return ((uint64_t)ptr) | 1; }
static inline uint64_t TAG(node_t *ptr)   { return ((uint64_t)ptr) | 2; }
static inline uint64_t UNTAG(node_t *ptr) { return ((uint64_t)ptr) & 0xfffffffffffffffd; }
static inline node_t *ADDRESS(volatile node_t *ptr) { return (node_t *)(((uint64_t)ptr) & 0xfffffffffffffffc); }
#define max(a, b) ((a) > (b) ? (a) : (b))

static node_t *create_node(skey_t k, sval_t value)
{
    node_t *n = (node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->left = NULL; n->right = NULL; n->key = k; n->value = value;
    return n;
}

static node_t *initialize_tree(void)
{
    node_t *r = create_node(INF2, 0), *s = create_node(INF1, 0);
    node_t *inf0 = create_node(INF0, 0), *inf1 = create_node(INF1, 0), *inf2 = create_node(INF2, 0);
    r->left = s; r->right = inf2;
    s->right = inf1; s->left = inf0;
    return r;
}

static seek_record_t *bst_seek(skey_t key, node_t *node_r)
{
    seek_record_t *seek_record = &seek_records[hartid()];
    seek_record_t l;
    node_t *node_s = ADDRESS(node_r->left);
    l.ancestor = node_r;
    l.successor = node_s;
    l.parent = node_s;
    l.leaf = ADDRESS(node_s->left);
    node_t *parent_field = (node_t *)l.parent->left;
    node_t *current_field = (node_t *)l.leaf->left;
    node_t *current = ADDRESS(current_field);
    while (current != NULL) {
        if (!GETTAG(parent_field)) { l.ancestor = l.parent; l.successor = l.leaf; }
        l.parent = l.leaf;
        l.leaf = current;
        parent_field = current_field;
        if (key < current->key) current_field = (node_t *)current->left;
        else current_field = (node_t *)current->right;
        current = ADDRESS(current_field);
    }
    seek_record->ancestor = l.ancestor;
    seek_record->successor = l.successor;
    seek_record->parent = l.parent;
    seek_record->leaf = l.leaf;
    return seek_record;
}

static sval_t bst_search(skey_t key, node_t *node_r)
{
    seek_record_t *seek_record = bst_seek(key, node_r);
    return seek_record->leaf->key == key ? seek_record->leaf->value : 0;
}

static bool_t bst_cleanup(skey_t key)
{
    seek_record_t *seek_record = &seek_records[hartid()];
    node_t *ancestor = seek_record->ancestor, *successor = seek_record->successor, *parent = seek_record->parent;
    node_t **succ_addr, **child_addr, **sibling_addr;
    if (key < ancestor->key) succ_addr = (node_t **)&(ancestor->left);
    else succ_addr = (node_t **)&(ancestor->right);
    if (key < parent->key) { child_addr = (node_t **)&(parent->left); sibling_addr = (node_t **)&(parent->right); }
    else { child_addr = (node_t **)&(parent->right); sibling_addr = (node_t **)&(parent->left); }
    node_t *chld = *((node_t *volatile *)child_addr);
    if (!GETFLAG(chld)) {
        chld = *((node_t *volatile *)sibling_addr);
        sibling_addr = child_addr;
    }
    while (1) {
        node_t *untagged = *((node_t *volatile *)sibling_addr);
        node_t *tagged = (node_t *)TAG(untagged);
        node_t *res = CAS_PTR(sibling_addr, untagged, tagged);
        if (res == untagged) break;
    }
    node_t *sibl = *((node_t *volatile *)sibling_addr);
    return CAS_PTR(succ_addr, ADDRESS(successor), UNTAG(sibl)) == ADDRESS(successor);
}

static bool_t bst_insert(skey_t key, sval_t val, node_t *node_r)
{
    node_t *new_internal = NULL, *new_node = NULL;
    int created = 0;
    while (1) {
        seek_record_t *seek_record = bst_seek(key, node_r);
        if (seek_record->leaf->key == key) return FALSE;
        node_t *parent = seek_record->parent, *leaf = seek_record->leaf;
        node_t **child_addr;
        if (key < parent->key) child_addr = (node_t **)&(parent->left);
        else child_addr = (node_t **)&(parent->right);
        if (!created) {
            new_internal = create_node(max(key, leaf->key), 0);
            new_node = create_node(key, val);
            created = 1;
        } else {
            new_internal->key = max(key, leaf->key);
        }
        if (key < leaf->key) { new_internal->left = new_node; new_internal->right = leaf; }
        else { new_internal->right = new_node; new_internal->left = leaf; }
        __asm__ volatile("fence w,w" ::: "memory");          /* the nodes before they are published */
        node_t *result = CAS_PTR(child_addr, ADDRESS(leaf), ADDRESS(new_internal));
        if (result == ADDRESS(leaf)) return TRUE;
        node_t *chld = *((node_t *volatile *)child_addr);
        if ((ADDRESS(chld) == leaf) && (GETFLAG(chld) || GETTAG(chld))) bst_cleanup(key);
    }
}

// 1 if this call removed key (ASCYLIB returns the value; every value here is
// the key + 1, never 0).
static int bst_remove(skey_t key, node_t *node_r)
{
    bool_t injecting = TRUE;
    node_t *leaf = NULL;
    while (1) {
        seek_record_t *seek_record = bst_seek(key, node_r);
        node_t *parent = seek_record->parent;
        node_t **child_addr;
        if (key < parent->key) child_addr = (node_t **)&(parent->left);
        else child_addr = (node_t **)&(parent->right);
        if (injecting == TRUE) {
            leaf = seek_record->leaf;
            if (leaf->key != key) return 0;
            node_t *lf = ADDRESS(leaf);
            node_t *result = CAS_PTR(child_addr, lf, FLAG(lf));
            if (result == ADDRESS(leaf)) {
                injecting = FALSE;
                if (bst_cleanup(key) == TRUE) return 1;
            } else {
                node_t *chld = *((node_t *volatile *)child_addr);
                if ((ADDRESS(chld) == leaf) && (GETFLAG(chld) || GETTAG(chld))) bst_cleanup(key);
            }
        } else {
            if (seek_record->leaf != leaf) return 1;
            if (bst_cleanup(key) == TRUE) return 1;
        }
    }
}

static uint32_t bst_size(volatile node_t *node)
{
    if (node == NULL) return 0;
    if ((node->left == NULL) && (node->right == NULL)) return node->key < INF0 ? 1 : 0;
    uint32_t l = 0, r = 0;
    if (!GETFLAG(node->left) && !GETTAG(node->left)) l = bst_size(node->left);
    if (!GETFLAG(node->right) && !GETTAG(node->right)) r = bst_size(node->right);
    return l + r;
}

static void set_init(void)        { root = initialize_tree(); }
static int  set_insert(int64_t k) { return bst_insert(k, k + 1, root); }
static int  set_delete(int64_t k) { return bst_remove(k, root); }
static int  set_find(int64_t k)   { return bst_search(k, root) != 0; }
static long set_size(void)        { return bst_size(root); }
static int  set_sane(void)        { return 1; }

int main(void) { as_run(); }
