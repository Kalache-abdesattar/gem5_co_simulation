/*
 * as_ll_harris_opt — Harris's lock-free sorted list with ASCY's
 * optimisations (ASCYLIB linkedlist-harris_opt), on NHARTS harts.
 *
 * A node is logically deleted by marking the low bit of its next pointer,
 * then unlinked by a CAS on its predecessor. ASCY's changes to Harris's
 * algorithm: a find walks the list and stores nothing, never helping, so
 * it is wait-free; an update's search unlinks each marked node it passes,
 * one CAS each, rather than a whole run at once, and goes on whether or
 * not the CAS succeeded; an insert whose CAS fails searches again.
 *
 * Port: ASCYLIB's harris_opt.c (physical_delete_right, list_search,
 * harris_find, harris_insert, harris_delete, set_size) and linkedlist.c
 * (new_node, set_new) as they are; CAS_PTR from LR/SC, a full barrier, so a
 * new node's fields are written before it is linked; 32-byte nodes, two
 * to a line (ASCYLIB's, without PAD), from a bump pool, never reused; keys
 * k + 1, values k + 1.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the unmarked nodes in strictly
 * increasing key order, every value its key. (A marked node may stay linked
 * when its unlinking CAS lost, until a search passes it.)
 *
 * Reference: T. L. Harris, "A pragmatic implementation of non-blocking
 * linked-lists", DISC 2001; T. David, R. Guerraoui and V. Trigonakis,
 * "Asynchronized concurrency: the secret to scaling concurrent search data
 * structures", ASPLOS 2015.
 */
#include "as_set.h"

typedef int64_t skey_t;
typedef int64_t sval_t;

typedef volatile struct node {
    skey_t key;
    sval_t val;
    volatile struct node *next;
    uint8_t padding32[8];
} node_t;
_Static_assert(sizeof(node_t) == 32, "32-byte nodes");

typedef struct { node_t *head; uint8_t pad[56]; } intset_t;

DEFINE_POOL(nodes, node_t, 2 * AS_POOL_NODES);      /* an insert's lost CASes take nodes too */
static intset_t the_list __attribute__((aligned(64)));

static inline int is_marked_ref(node_t *i) { return (int)((uintptr_t)i & 0x1L); }
static inline node_t *get_unmarked_ref(node_t *w) { return (node_t *)((uintptr_t)w & ~0x1L); }
static inline node_t *get_marked_ref(node_t *w) { return (node_t *)((uintptr_t)w | 0x1L); }

static node_t *new_node(skey_t key, sval_t val, node_t *next)
{
    node_t *node = (node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->key = key;
    node->val = val;
    node->next = next;
    return node;
}

static inline int physical_delete_right(node_t *left_node, node_t *right_node)
{
    node_t *new_next = get_unmarked_ref(right_node->next);
    node_t *res = (node_t *)CAS_PTR(&left_node->next, right_node, new_next);
    return res == right_node;
}

static inline node_t *list_search(intset_t *set, skey_t key, node_t **left_node_ptr)
{
    node_t *left_node = set->head;
    node_t *right_node = set->head->next;
    while (1) {
        if (!is_marked_ref(right_node->next)) {
            if (right_node->key >= key) break;
            left_node = right_node;
        } else {
            physical_delete_right(left_node, right_node);
        }
        right_node = get_unmarked_ref(right_node->next);
    }
    *left_node_ptr = left_node;
    return right_node;
}

static sval_t harris_find(intset_t *set, skey_t key)
{
    node_t *node = set->head->next;
    while (node->key < key) node = get_unmarked_ref(node->next);
    if (node->key == key && !is_marked_ref(node->next)) return node->val;
    return 0;
}

static int harris_insert(intset_t *set, skey_t key, sval_t val)
{
    do {
        node_t *left_node;
        node_t *right_node = list_search(set, key, &left_node);
        if (right_node->key == key) return 0;
        node_t *node_to_add = new_node(key, val, right_node);
        if ((node_t *)CAS_PTR(&left_node->next, right_node, node_to_add) == right_node) return 1;
    } while (1);                                    /* ASCYLIB frees node_to_add */
}

static sval_t harris_delete(intset_t *set, skey_t key)
{
    node_t *cas_result, *unmarked_ref, *left_node, *right_node;
    do {
        right_node = list_search(set, key, &left_node);
        if (right_node->key != key) return 0;
        unmarked_ref = get_unmarked_ref(right_node->next);      /* mark right_node as deleted */
        node_t *marked_ref = get_marked_ref(unmarked_ref);
        cas_result = (node_t *)CAS_PTR(&right_node->next, unmarked_ref, marked_ref);
    } while (cas_result != unmarked_ref);
    sval_t ret = right_node->val;
    physical_delete_right(left_node, right_node);
    return ret;
}

static void set_init(void)
{
    node_t *max = new_node(INT64_MAX, 0, NULL);
    the_list.head = new_node(INT64_MIN, 0, max);
}
static int  set_insert(int64_t k) { return harris_insert(&the_list, k + 1, k + 1); }
static int  set_delete(int64_t k) { return harris_delete(&the_list, k + 1) != 0; }
static int  set_find(int64_t k)   { return harris_find(&the_list, k + 1) != 0; }

static long set_size(void)
{
    long size = 0;
    node_t *node = get_unmarked_ref(the_list.head->next);
    while (get_unmarked_ref(node->next) != NULL) {
        if (!is_marked_ref(node->next)) size++;
        node = get_unmarked_ref(node->next);
    }
    return size;
}

static int set_sane(void)
{
    int64_t last = INT64_MIN, lastm = INT64_MIN;
    node_t *n = get_unmarked_ref(the_list.head->next);
    for (; get_unmarked_ref(n->next) != NULL; n = get_unmarked_ref(n->next)) {
        if (n->key < lastm || n->key < 1 || n->key > AS_KEYS || n->val != n->key) return 0;
        lastm = n->key;
        if (is_marked_ref(n->next)) continue;
        if (n->key <= last) return 0;
        last = n->key;
    }
    return n->key == INT64_MAX && !is_marked_ref(the_list.head->next);
}

int main(void) { as_run(); }
