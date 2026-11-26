/*
 * as_pugh — Pugh's concurrent sorted linked list with a lock per node
 * (ASCYLIB linkedlist-pugh), on NHARTS harts.
 *
 * Searches take no lock. An update finds its place without locks, gives up
 * at once if the key is (insert) or is not (delete) there, then locks the
 * predecessor and walks on hand over hand while keys are smaller; a delete
 * also locks the victim and points it back at its predecessor, so a search
 * standing on it walks back into the list. Every node's lock is a word in
 * its own line, taken by LR/SC from any hart.
 *
 * Port: ASCYLIB's pugh.c with PUGH_RO_FAIL (its default) and no global lock:
 * search_weak_left/right, search_strong_cond, list_search/insert/delete;
 * the locks a test-and-test-and-set on LR/SC with acquire and release
 * fences; nodes from a bump pool, never reused.
 *
 * Check: as_set.h — a mixed random workload, every key's successful inserts
 * and deletes against its membership; the list sorted and unlocked at rest.
 *
 * Reference: W. Pugh, "Concurrent maintenance of skip lists", UMD
 * CS-TR-2222, 1990; T. David et al., ASCYLIB, ASPLOS 2015.
 */
#include "as_set.h"

typedef struct node_l {
    int64_t key;
    int64_t val;
    struct node_l *volatile next;
    volatile uint32_t lock;
    uint8_t padding[64 - 28];
} __attribute__((aligned(64))) node_l_t;

DEFINE_POOL(nodes, node_l_t, AS_POOL_NODES);
static node_l_t *head;

static void LOCK(volatile uint32_t *l)
{
    uint32_t tmp;
    __asm__ volatile(
        "1: lw     %0, %1     \n"      /* test ... */
        "   bnez   %0, 1b     \n"
        "   lr.w   %0, %1     \n"      /* ... and test-and-set */
        "   bnez   %0, 1b     \n"
        "   li     %0, 1      \n"
        "   sc.w   %0, %0, %1 \n"
        "   bnez   %0, 1b     \n"
        "   fence  r, rw      \n"
        : "=&r"(tmp), "+A"(*l) : : "memory");
}
static void UNLOCK(volatile uint32_t *l)
{
    __asm__ volatile("fence rw, w" ::: "memory");
    *l = 0;
}

static node_l_t *new_node_l(int64_t key, int64_t val, node_l_t *next)
{
    node_l_t *n = (node_l_t *)pool_alloc(&nodes);
    if (!n) cosim_fail(__LINE__);
    n->key = key; n->val = val; n->next = next; n->lock = 0;
    __asm__ volatile("fence w,w" ::: "memory");          /* the node before it is published */
    return n;
}

static node_l_t *search_weak_left(int64_t key)
{
    node_l_t *pred = head, *succ = pred->next;
    while (succ->key < key) { pred = succ; succ = succ->next; }
    return pred;
}

static node_l_t *search_weak_right(int64_t key)
{
    node_l_t *succ = head->next;
    while (succ->key < key) succ = succ->next;
    return succ;
}

static node_l_t *search_strong_cond(int64_t key, node_l_t **right, int equal)
{
    node_l_t *pred = search_weak_left(key), *succ = pred->next;
    if ((succ->key == key) == equal) return 0;
    LOCK(&pred->lock);
    succ = pred->next;
    while (succ->key < key) {
        UNLOCK(&pred->lock);
        pred = succ;
        LOCK(&pred->lock);
        succ = pred->next;
    }
    *right = succ;
    return pred;
}

static int list_search(int64_t key)
{
    node_l_t *right = search_weak_right(key);
    return right->key == key;
}

static int list_insert(int64_t key, int64_t val)
{
    int result = 1;
    node_l_t *right, *left = search_strong_cond(key, &right, 1);
    if (left == NULL) return 0;
    if (right->key == key) result = 0;
    else left->next = new_node_l(key, val, left->next);
    UNLOCK(&left->lock);
    return result;
}

static int list_delete(int64_t key)
{
    int result = 0;
    node_l_t *right, *left = search_strong_cond(key, &right, 0);
    if (left == NULL) return 0;
    if (right->key == key) {
        LOCK(&right->lock);
        result = 1;
        left->next = right->next;
        right->next = left;
        UNLOCK(&right->lock);
    }
    UNLOCK(&left->lock);
    return result;
}

static void set_init(void)
{
    node_l_t *max = new_node_l(INT64_MAX, 0, NULL);
    head = new_node_l(INT64_MIN, 0, max);
}
static int  set_insert(int64_t k) { return list_insert(k, k); }
static int  set_delete(int64_t k) { return list_delete(k); }
static int  set_find(int64_t k)   { return list_search(k); }

static long set_size(void)
{
    long size = 0;
    for (node_l_t *n = head->next; n->next != NULL; n = n->next) size++;
    return size;
}

// At rest: keys strictly increasing and every lock free.
static int set_sane(void)
{
    int64_t last = INT64_MIN;
    if (head->lock) return 0;
    for (node_l_t *n = head->next; n->next != NULL; n = n->next) {
        if (n->key <= last || n->lock) return 0;
        last = n->key;
    }
    return 1;
}

int main(void) { as_run(); }
