/*
 * as_howley — Howley and Jones's lock-free internal binary search tree
 * (ASCYLIB bst-howley), on NHARTS harts.
 *
 * Keys live in every node, as in a sequential BST. Each node has an op word:
 * a pointer to an operation record and two flag bits (none, mark, childcas,
 * relocate). An insert flags its parent with a child-CAS record and CASes the
 * new leaf in; a delete of a node with fewer than two children marks it and
 * splices it out with a child-CAS on its parent. A delete of a node with two
 * children relocates: it flags the successor (the minimum of the right
 * subtree) with a relocate record, CASes the record into the victim's op
 * word, CASes the successor's key and value into the victim — the key field
 * itself changes under concurrent searches — and splices the successor out.
 * Anyone meeting a flagged op word helps the operation through; a search
 * restarts if a node it relied on changed meanwhile.
 *
 * Port: ASCYLIB's bst_howley.c (bst_find, _contains, _add, _remove, the
 * helpers, bst_size) as it is; each op word's load ordered before the
 * children's and key's, and those before the op word's re-reading (fence
 * r,r), which the algorithm needs and x86 gives for free; CAS_PTR, CAS_U32
 * from LR/SC; keys k + 1, the root's being 0; values (k + 1) << 2, the low
 * bits being ASCYLIB's found/not-found codes; nodes and operation records
 * from bump pools, never reused (ASCYLIB's ssmem frees them).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the tree a binary search tree,
 * no op word left in childcas or relocate. (A marked node may stay linked
 * when its splice lost a race, until a search passes it and helps.)
 *
 * Reference: S. V. Howley and J. Jones, "A non-blocking internal binary
 * search tree", SPAA 2012; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

#define STATE_OP_NONE       0
#define STATE_OP_MARK       1
#define STATE_OP_CHILDCAS   2
#define STATE_OP_RELOCATE   3
#define STATE_OP_ONGOING    0
#define STATE_OP_SUCCESSFUL 1
#define STATE_OP_FAILED     2
#define NOT_FOUND_L 0x1
#define NOT_FOUND_R 0x2
#define ABORT       0x3

typedef union operation_t operation_t;
typedef struct node_t node_t;
typedef struct { uint8_t is_left; node_t *expected; node_t *update; } child_cas_op_t;
typedef struct {
    volatile uint32_t state;
    node_t *dest;
    operation_t *dest_op;
    int64_t remove_key, remove_value, replace_key, replace_value;
} relocate_op_t;
union operation_t { child_cas_op_t child_cas_op; relocate_op_t relocate_op; uint8_t padding[64]; };
struct node_t {
    volatile int64_t key;
    volatile int64_t value;
    operation_t *volatile op;
    node_t *volatile left;
    node_t *volatile right;
    uint8_t padding[64 - 40];
} __attribute__((aligned(64)));

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
DEFINE_POOL(ops, operation_t, 6 * AS_POOL_NODES);      /* helpers take records too */
static node_t *root;
static const int64_t val_mask = ~(int64_t)0x3;

static inline uint64_t GETFLAG(operation_t *p) { return ((uint64_t)p) & 3; }
static inline operation_t *FLAG(operation_t *p, uint64_t f) { return (operation_t *)((((uint64_t)p) & ~3ULL) | f); }
static inline operation_t *UNFLAG(operation_t *p) { return (operation_t *)(((uint64_t)p) & ~3ULL); }
static inline int ISNULL(node_t *n) { return n == NULL || (((uint64_t)n) & 1); }
static inline node_t *SETNULL(node_t *n) { return (node_t *)((((uint64_t)n) & ~1ULL) | 1); }
#define CAS_OP(a, o, n) ((operation_t *)conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)))
#define CAS_U32(a, o, n) conc_cas32((a), (o), (n))
#define CAS_I64(a, o, n) ((int64_t)conc_cas64((volatile uint64_t *)(a), (uint64_t)(o), (uint64_t)(n)))
#define RR() __asm__ volatile("fence r,r" ::: "memory")

static node_t *create_node(int64_t key, int64_t value)
{
    node_t *n = (node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->value = value; n->op = NULL; n->right = NULL; n->left = NULL;
    return n;
}

static operation_t *alloc_op(void)
{
    operation_t *o = (operation_t *)pool_alloc(&ops);
    if (!o) cosim_fail(__LINE__);
    return o;
}

static void bst_help_child_cas(operation_t *op, node_t *dest);
static int bst_help_relocate(operation_t *op, node_t *pred, operation_t *pred_op, node_t *curr);
static void bst_help_marked(node_t *pred, operation_t *pred_op, node_t *curr);
static void bst_help(node_t *pred, operation_t *pred_op, node_t *curr, operation_t *curr_op);

static int64_t bst_find(int64_t k, node_t **pred, operation_t **pred_op, node_t **curr,
                        operation_t **curr_op, node_t *aux_root)
{
    int64_t result, curr_key;
    node_t *next, *last_right;
    operation_t *last_right_op;
retry:
    result = NOT_FOUND_R;
    *curr = aux_root;
    *curr_op = (*curr)->op;
    RR();
    if (GETFLAG(*curr_op) != STATE_OP_NONE) {
        if (aux_root == root) {
            bst_help_child_cas(UNFLAG(*curr_op), *curr);
            goto retry;
        } else return ABORT;
    }
    next = (*curr)->right;
    last_right = *curr;
    last_right_op = *curr_op;
    while (!ISNULL(next)) {
        *pred = *curr;
        *pred_op = *curr_op;
        *curr = next;
        *curr_op = (*curr)->op;
        RR();                                   /* the op word before the key and children */
        if (GETFLAG(*curr_op) != STATE_OP_NONE) {
            bst_help(*pred, *pred_op, *curr, *curr_op);
            goto retry;
        }
        curr_key = (*curr)->key;
        if (k < curr_key) {
            result = NOT_FOUND_L;
            next = (*curr)->left;
        } else if (k > curr_key) {
            result = NOT_FOUND_R;
            next = (*curr)->right;
            last_right = *curr;
            last_right_op = *curr_op;
        } else {
            result = (*curr)->value;
            break;
        }
    }
    RR();                                       /* what was read before the op words again */
    if (!(result & val_mask) && last_right_op != last_right->op) goto retry;
    if ((*curr)->op != *curr_op) goto retry;
    return result;
}

static int64_t bst_contains(int64_t k)
{
    node_t *pred, *curr;
    operation_t *pred_op, *curr_op;
    int64_t res = bst_find(k, &pred, &pred_op, &curr, &curr_op, root);
    return (res & val_mask) ? res : 0;
}

static int bst_add(int64_t k, int64_t v)
{
    node_t *pred, *curr, *new_node = NULL;
    operation_t *pred_op, *curr_op, *cas_op;
    int64_t result;
    while (1) {
        result = bst_find(k, &pred, &pred_op, &curr, &curr_op, root);
        if (result & val_mask) return 0;
        if (new_node == NULL) new_node = create_node(k, v);
        int is_left = (result == NOT_FOUND_L);
        node_t *old = is_left ? curr->left : curr->right;
        cas_op = alloc_op();
        cas_op->child_cas_op.is_left = (uint8_t)is_left;
        cas_op->child_cas_op.expected = old;
        cas_op->child_cas_op.update = new_node;
        if (CAS_OP(&curr->op, curr_op, FLAG(cas_op, STATE_OP_CHILDCAS)) == curr_op) {
            bst_help_child_cas(cas_op, curr);
            return 1;
        }
    }
}

static void bst_help_child_cas(operation_t *op, node_t *dest)
{
    node_t *volatile *address = op->child_cas_op.is_left ? &dest->left : &dest->right;
    (void)CAS_PTR(address, op->child_cas_op.expected, op->child_cas_op.update);
    (void)CAS_OP(&dest->op, FLAG(op, STATE_OP_CHILDCAS), FLAG(op, STATE_OP_NONE));
}

static int64_t bst_remove(int64_t k)
{
    node_t *pred, *curr, *replace;
    int64_t val;
    operation_t *pred_op, *curr_op, *replace_op, *reloc_op = NULL;
    while (1) {
        int64_t res = bst_find(k, &pred, &pred_op, &curr, &curr_op, root);
        if (!(res & val_mask)) return 0;
        if (ISNULL(curr->right) || ISNULL(curr->left)) {        /* fewer than two children */
            if (CAS_OP(&curr->op, curr_op, FLAG(curr_op, STATE_OP_MARK)) == curr_op) {
                bst_help_marked(pred, pred_op, curr);
                return res;
            }
        } else {                                                 /* two children */
            val = bst_find(k, &pred, &pred_op, &replace, &replace_op, curr);
            if (val == ABORT || curr->op != curr_op) continue;
            reloc_op = alloc_op();
            reloc_op->relocate_op.state = STATE_OP_ONGOING;
            reloc_op->relocate_op.dest = curr;
            reloc_op->relocate_op.dest_op = curr_op;
            reloc_op->relocate_op.remove_key = k;
            reloc_op->relocate_op.remove_value = res;
            reloc_op->relocate_op.replace_key = replace->key;
            reloc_op->relocate_op.replace_value = replace->value;
            if (CAS_OP(&replace->op, replace_op, FLAG(reloc_op, STATE_OP_RELOCATE)) == replace_op) {
                if (bst_help_relocate(reloc_op, pred, pred_op, replace)) return res;
            }
        }
    }
}

static int bst_help_relocate(operation_t *op, node_t *pred, operation_t *pred_op, node_t *curr)
{
    uint32_t seen_state = op->relocate_op.state;
    if (seen_state == STATE_OP_ONGOING) {
        operation_t *seen_op = CAS_OP(&op->relocate_op.dest->op, op->relocate_op.dest_op, FLAG(op, STATE_OP_RELOCATE));
        if (seen_op == op->relocate_op.dest_op || seen_op == FLAG(op, STATE_OP_RELOCATE)) {
            (void)CAS_U32(&op->relocate_op.state, STATE_OP_ONGOING, STATE_OP_SUCCESSFUL);
            seen_state = STATE_OP_SUCCESSFUL;
        } else {
            seen_state = CAS_U32(&op->relocate_op.state, STATE_OP_ONGOING, STATE_OP_FAILED);
        }
    }
    if (seen_state == STATE_OP_SUCCESSFUL) {
        (void)CAS_I64(&op->relocate_op.dest->key, op->relocate_op.remove_key, op->relocate_op.replace_key);
        (void)CAS_I64(&op->relocate_op.dest->value, op->relocate_op.remove_value, op->relocate_op.replace_value);
        (void)CAS_OP(&op->relocate_op.dest->op, FLAG(op, STATE_OP_RELOCATE), FLAG(op, STATE_OP_NONE));
    }
    int result = (seen_state == STATE_OP_SUCCESSFUL);
    if (op->relocate_op.dest == curr) return result;
    (void)CAS_OP(&curr->op, FLAG(op, STATE_OP_RELOCATE), FLAG(op, result ? STATE_OP_MARK : STATE_OP_NONE));
    if (result) {
        if (op->relocate_op.dest == pred) pred_op = FLAG(op, STATE_OP_NONE);
        bst_help_marked(pred, pred_op, curr);
    }
    return result;
}

static void bst_help_marked(node_t *pred, operation_t *pred_op, node_t *curr)
{
    node_t *new_ref;
    if (ISNULL(curr->left)) new_ref = ISNULL(curr->right) ? SETNULL(curr) : curr->right;
    else new_ref = curr->left;
    operation_t *cas_op = alloc_op();
    cas_op->child_cas_op.is_left = (uint8_t)(curr == pred->left);
    cas_op->child_cas_op.expected = curr;
    cas_op->child_cas_op.update = new_ref;
    if (CAS_OP(&pred->op, pred_op, FLAG(cas_op, STATE_OP_CHILDCAS)) == pred_op)
        bst_help_child_cas(cas_op, pred);
}

static void bst_help(node_t *pred, operation_t *pred_op, node_t *curr, operation_t *curr_op)
{
    if (GETFLAG(curr_op) == STATE_OP_CHILDCAS) bst_help_child_cas(UNFLAG(curr_op), curr);
    else if (GETFLAG(curr_op) == STATE_OP_RELOCATE) (void)bst_help_relocate(UNFLAG(curr_op), pred, pred_op, curr);
    else if (GETFLAG(curr_op) == STATE_OP_MARK) bst_help_marked(pred, pred_op, curr);
}

static long bst_size_rec(node_t *node)
{
    if (ISNULL(node)) return 0;
    if (GETFLAG(node->op) != STATE_OP_MARK) return 1 + bst_size_rec(node->right) + bst_size_rec(node->left);
    return bst_size_rec(node->right) + bst_size_rec(node->left);
}

static void set_init(void) { root = create_node(0, 0); }
static int  set_insert(int64_t k) { return bst_add(k + 1, (k + 1) << 2); }
static int  set_delete(int64_t k) { return bst_remove(k + 1) != 0; }
static int  set_find(int64_t k)   { return bst_contains(k + 1) != 0; }
static long set_size(void)        { return bst_size_rec(root) - 1; }   /* not the root */

static int sane(node_t *n, int64_t lo, int64_t hi)
{
    if (ISNULL(n)) return 1;
    uint64_t f = GETFLAG(n->op);
    if (f == STATE_OP_CHILDCAS || f == STATE_OP_RELOCATE) return 0;
    if (n->key < lo || n->key > hi || (n != root && n->value != n->key << 2)) return 0;
    return sane(n->left, lo, n->key - 1) && sane(n->right, n->key + 1, hi);
}
static int set_sane(void) { return sane(root, 0, INT64_MAX); }

int main(void) { as_run(); }
