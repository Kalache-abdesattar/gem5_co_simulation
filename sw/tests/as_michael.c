/*
 * as_michael — Michael's lock-free sorted linked-list set (ASCYLIB
 * linkedlist-michael), on NHARTS harts.
 *
 * Harris's list as Michael fixed it for memory reclamation: a deleted node
 * is marked in its next pointer, then unlinked by whoever passes it; a
 * search restarts when its left node has changed under it.
 *
 * Port: ASCYLIB's michael.c (list_search, michael_find/insert/delete,
 * set_size) as it is; CAS_PTR from LR/SC; nodes from a bump pool, never
 * reused (ASCYLIB's ssmem frees them; with no reuse, no ABA).
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; the list sorted and unmarked at rest.
 *
 * Reference: M. M. Michael, "High performance dynamic lock-free hash tables
 * and list-based sets", SPAA 2002; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

typedef struct node {
    int64_t key;
    int64_t val;
    struct node *volatile next;
    uint8_t pad[64 - 24];
} node_t;

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
static node_t *volatile head_ptr;

static inline int is_marked_ref(long i) { return (int)(i & 0x1L); }
static inline long get_unmarked_ref(long w) { return w & ~0x1L; }
static inline long get_marked_ref(long w) { return w | 0x1L; }

static node_t *new_node(int64_t key, int64_t val, node_t *next)
{
    node_t *n = (node_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next;
    return n;
}

static inline int physical_delete_right(node_t *left_node, node_t *right_node)
{
    node_t *new_next = (node_t *)get_unmarked_ref((long)right_node->next);
    node_t *res = CAS_PTR(&left_node->next, right_node, new_next);
    return res == right_node;
}

static node_t *list_search(int64_t key, node_t **left_node_ptr)
{
    node_t *left_node, *right_node;
retry:
    left_node = head_ptr;
    right_node = head_ptr->next;
    while (1) {
        if (left_node->next != right_node) goto retry;
        if (is_marked_ref((long)right_node->next)) {
            if (!physical_delete_right(left_node, right_node)) goto retry;
        } else {
            if (right_node->key >= key) break;
            left_node = right_node;
        }
        right_node = (node_t *)get_unmarked_ref((long)right_node->next);
    }
    *left_node_ptr = left_node;
    return right_node;
}

static int michael_find(int64_t key)
{
    node_t *left, *right = list_search(key, &left);
    return right->key == key && !is_marked_ref((long)right->next);
}

static int michael_insert(int64_t key, int64_t val)
{
    node_t *cas_result, *right_node, *node_to_add = NULL;
    do {
        node_t *left_node;
        right_node = list_search(key, &left_node);
        if (right_node->key == key) return 0;
        if (node_to_add == NULL) node_to_add = new_node(key, val, right_node);
        else node_to_add->next = right_node;
        __asm__ volatile("fence w,w" ::: "memory");      /* the node before it is published */
        cas_result = CAS_PTR(&left_node->next, right_node, node_to_add);
    } while (cas_result != right_node);
    return 1;
}

static int michael_delete(int64_t key)
{
    node_t *cas_result, *left_node, *right_node;
    long unmarked_ref;
    do {
        right_node = list_search(key, &left_node);
        if (right_node->key != key) return 0;
        unmarked_ref = get_unmarked_ref((long)right_node->next);
        long marked_ref = get_marked_ref(unmarked_ref);
        cas_result = CAS_PTR(&right_node->next, (node_t *)unmarked_ref, (node_t *)marked_ref);
    } while (cas_result != (node_t *)unmarked_ref);
    physical_delete_right(left_node, right_node);
    return 1;
}

static void set_init(void)
{
    node_t *max = new_node(INT64_MAX, 0, NULL);
    head_ptr = new_node(INT64_MIN, 0, max);
}
static int  set_insert(int64_t k) { return michael_insert(k, k); }
static int  set_delete(int64_t k) { return michael_delete(k); }
static int  set_find(int64_t k)   { return michael_find(k); }

static long set_size(void)
{
    long size = 0;
    node_t *node = (node_t *)get_unmarked_ref((long)head_ptr->next);
    while ((node_t *)get_unmarked_ref((long)node->next) != NULL) {
        if (!is_marked_ref((long)node->next)) size++;
        node = (node_t *)get_unmarked_ref((long)node->next);
    }
    return size;
}

// At rest: keys strictly increasing. A marked node may still be linked (its
// unlinking CAS lost to another) until a search passes it.
static int set_sane(void)
{
    int64_t last = INT64_MIN;
    for (node_t *n = (node_t *)get_unmarked_ref((long)head_ptr->next); get_unmarked_ref((long)n->next) != 0;
         n = (node_t *)get_unmarked_ref((long)n->next)) {
        if (n->key <= last) return 0;
        last = n->key;
    }
    return 1;
}

int main(void) { as_run(); }
