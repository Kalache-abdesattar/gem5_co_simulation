/*
 * sb_selfish — Gibson and Gramoli's selfish list: Fomitchev and Ruppert's
 * lock-free list with a wait-free lookup (Synchrobench linkedlists/selfish),
 * on NHARTS harts.
 *
 * Every next pointer carries two bits: flag (its successor is about to be
 * deleted) and mark (this node is deleted). A delete flags the predecessor's
 * pointer, sets the victim's backlink to the predecessor, marks the victim's
 * pointer and swings the predecessor past it — three CASes, each of which
 * any hart that runs into the state helps through. A hart whose CAS fails on
 * a marked node walks back along backlinks instead of restarting from the
 * head. The lookup is "selfish": it helps nobody and never retries, just
 * walks and reads the mark.
 *
 * Port: Synchrobench's selfish.c (the fomitchev_ helpers, set_contains,
 * set_insert, set_remove) and mixin.c (the sentinels, set_size) as they
 * are, with C11 atomics (<stdatomic.h>, sequentially consistent, as
 * written); nodes from a bump pool, never reused, unpadded and packed as
 * calloc packs them, so neighbours share lines.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; at rest the list sorted, no pointer
 * in it flagged or marked.
 *
 * Reference: J. Gibson and V. Gramoli, "Why non-blocking operations should
 * be selfish", DISC 2015; M. Fomitchev and E. Ruppert, "Lock-free linked
 * lists and skip lists", PODC 2004.
 */
#include <stdatomic.h>
#include "as_set.h"

typedef int64_t val_t;

typedef struct node node_t;
struct node {
    val_t val;
    _Atomic(struct node *) next;
    struct node *backlink;
};                           /* 24 bytes, unpadded as Synchrobench's */

DEFINE_POOL(nodes, node_t, AS_POOL_NODES);
static struct { node_t *head; uint8_t pad[56]; } set __attribute__((aligned(64)));

static node_t *new_node(val_t val, node_t *next)
{
    node_t *node = (node_t *)pool_alloc(&nodes);
    if (!node) cosim_fail(__LINE__);
    node->val = val; node->backlink = NULL;
    atomic_init(&node->next, next);
    return node;
}

static inline int is_marked(node_t *n) { return (int)((uintptr_t)n & (uintptr_t)2); }
static inline int is_flagged(node_t *n) { return (int)((uintptr_t)n & (uintptr_t)1); }
static inline node_t *get_right(node_t *n) { return (node_t *)((uintptr_t)n & ~(uintptr_t)3); }
static inline node_t *pack_tuple(node_t *right, int mark, int flag)
{
    uintptr_t tuple = (uintptr_t)get_right(right);
    if (flag) tuple |= (uintptr_t)1;
    if (mark) tuple |= (uintptr_t)2;
    return (node_t *)tuple;
}

static void fomitchev_helpmarked(node_t *prev_node, node_t *del_node);
static void fomitchev_helpflagged(node_t *prev_node, node_t *del_node);
static void fomitchev_trymark(node_t *del_node);

static void fomitchev_searchfrom(val_t val, node_t *curr_node, node_t **n1, node_t **n2)
{
    node_t *next_node = get_right(curr_node->next);
    while (next_node->val <= val) {
        while (is_marked(next_node->next) &&
               (!is_marked(curr_node->next) || get_right(curr_node->next) != next_node)) {
            if (get_right(curr_node->next) == next_node) fomitchev_helpmarked(curr_node, next_node);
            next_node = get_right(curr_node->next);
        }
        if (next_node->val <= val) {
            curr_node = next_node;
            next_node = get_right(curr_node->next);
        }
    }
    *n1 = curr_node;
    *n2 = next_node;
}

static void fomitchev_searchfrom2(val_t val, node_t *curr_node, node_t **n1, node_t **n2)
{
    node_t *next_node = get_right(curr_node->next);
    while (next_node->val < val) {
        while (is_marked(next_node->next) &&
               (!is_marked(curr_node->next) || get_right(curr_node->next) != next_node)) {
            if (get_right(curr_node->next) == next_node) fomitchev_helpmarked(curr_node, next_node);
            next_node = get_right(curr_node->next);
        }
        if (next_node->val < val) {
            curr_node = next_node;
            next_node = get_right(curr_node->next);
        }
    }
    *n1 = curr_node;
    *n2 = next_node;
}

static void fomitchev_helpmarked(node_t *prev_node, node_t *del_node)
{
    node_t *next_node = get_right(del_node->next);
    node_t *expected = pack_tuple(del_node, 0, 1);
    atomic_compare_exchange_strong(&prev_node->next, &expected, pack_tuple(next_node, 0, 0));
}

static void fomitchev_helpflagged(node_t *prev_node, node_t *del_node)
{
    del_node->backlink = prev_node;
    if (!is_marked(del_node->next)) fomitchev_trymark(del_node);
    fomitchev_helpmarked(prev_node, del_node);
}

static void fomitchev_trymark(node_t *del_node)
{
    do {
        node_t *next_node = get_right(del_node->next);
        node_t *expected = pack_tuple(next_node, 0, 0);
        atomic_compare_exchange_strong(&del_node->next, &expected, pack_tuple(next_node, 1, 0));
        if (is_flagged(expected)) fomitchev_helpflagged(del_node, get_right(expected));
    } while (!is_marked(del_node->next));
}

static int fomitchev_tryflag(node_t *prev_node, node_t *target_node, node_t **ret_node)
{
    for (;;) {
        if (prev_node->next == pack_tuple(target_node, 0, 1)) {
            *ret_node = prev_node;
            return 0;
        }
        node_t *expected = pack_tuple(target_node, 0, 0);
        atomic_compare_exchange_strong(&prev_node->next, &expected, pack_tuple(target_node, 0, 1));
        if (expected == pack_tuple(target_node, 0, 0)) {
            *ret_node = prev_node;
            return 1;
        }
        if (expected == pack_tuple(target_node, 0, 1)) {
            *ret_node = prev_node;
            return 0;
        }
        while (is_marked(prev_node->next)) prev_node = prev_node->backlink;
        node_t *del_node;
        fomitchev_searchfrom2(target_node->val, prev_node, &prev_node, &del_node);
        if (del_node != target_node) {
            *ret_node = NULL;
            return 0;
        }
    }
}

static int selfish_contains(val_t val)
{
    node_t *curr = set.head;
    int marked = 0;
    while (curr->val < val) {
        node_t *curr_next = curr->next;
        marked = is_marked(curr_next);
        curr = get_right(curr_next);
    }
    return curr->val == val && !marked;
}

static int selfish_insert(val_t val)
{
    node_t *prev_node, *next_node;
    fomitchev_searchfrom(val, set.head, &prev_node, &next_node);
    if (prev_node->val == val) return 0;
    node_t *newnode = new_node(val, NULL);
    for (;;) {
        node_t *prev_next = prev_node->next;
        if (is_flagged(prev_next)) {
            fomitchev_helpflagged(prev_node, get_right(prev_next));
        } else {
            newnode->next = pack_tuple(next_node, 0, 0);
            node_t *expected = pack_tuple(next_node, 0, 0);
            atomic_compare_exchange_strong(&prev_node->next, &expected, pack_tuple(newnode, 0, 0));
            if (expected == pack_tuple(next_node, 0, 0)) return 1;
            if (is_flagged(expected)) fomitchev_helpflagged(prev_node, get_right(expected));
            while (is_marked(prev_node->next)) prev_node = prev_node->backlink;
        }
        fomitchev_searchfrom(val, prev_node, &prev_node, &next_node);
        if (prev_node->val == val) return 0;
    }
}

static int selfish_remove(val_t val)
{
    node_t *prev_node, *del_node;
    fomitchev_searchfrom2(val, set.head, &prev_node, &del_node);
    if (del_node->val != val) return 0;
    int result = fomitchev_tryflag(prev_node, del_node, &prev_node);
    if (prev_node != NULL) fomitchev_helpflagged(prev_node, del_node);
    return result ? 1 : 0;
}

static void set_init(void)
{
    node_t *max = new_node(INT64_MAX, NULL);
    set.head = new_node(INT64_MIN, max);
}
static int set_insert(int64_t k) { return selfish_insert(k); }
static int set_delete(int64_t k) { return selfish_remove(k); }
static int set_find(int64_t k)   { return selfish_contains(k); }

static long set_size(void)
{
    long size = 0;
    for (node_t *curr = set.head->next; curr->next != NULL; curr = curr->next) size++;
    return size;
}

static int set_sane(void)
{
    val_t last = INT64_MIN;
    for (node_t *n = set.head; n != NULL; n = n->next) {
        node_t *nx = n->next;
        if (is_marked(nx) || is_flagged(nx)) return 0;
        if (n != set.head && n->val <= last) return 0;
        last = n->val;
    }
    return 1;
}

int main(void) { as_run(); }
