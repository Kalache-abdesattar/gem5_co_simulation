// One thread: sort, a list, a matrix, strings and malloc, over more memory
// than the caches. Prints a checksum that is the same on any machine.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int cmp(const void *a, const void *b) { uint32_t x = *(uint32_t *)a, y = *(uint32_t *)b; return x < y ? -1 : x > y; }
struct node { struct node *next; uint32_t v; char pad[48]; };
int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 2000;
    uint32_t *a = malloc(n * 4), x = 12345, h = 0;
    for (int i = 0; i < n; ++i) { x = x * 1664525 + 1013904223; a[i] = x; }
    qsort(a, n, 4, cmp);
    for (int i = 1; i < n; ++i) if (a[i - 1] > a[i]) { printf("unsorted\n"); return 1; }
    for (int i = 0; i < n; ++i) h = h * 33 + a[i];
    struct node *head = 0;
    for (int i = 0; i < n / 4; ++i) { struct node *p = malloc(sizeof *p); p->v = a[i]; p->next = head; memset(p->pad, i, 48); head = p; }
    for (struct node *p = head; p; p = p->next) h = h * 33 + p->v + (unsigned char)p->pad[17];
    static double m[24][24], k[24][24], q[24][24];
    for (int i = 0; i < 24; ++i) for (int j = 0; j < 24; ++j) { m[i][j] = i + j; k[i][j] = i - j; }
    for (int i = 0; i < 24; ++i) for (int j = 0; j < 24; ++j) for (int l = 0; l < 24; ++l) q[i][j] += m[i][l] * k[l][j];
    for (int i = 0; i < 24; ++i) h = h * 33 + (uint32_t)(int64_t)q[i][23 - i];
    char *s = malloc(4096);
    s[0] = 0;
    for (int i = 0; i < 100; ++i) sprintf(s + strlen(s), "%d,", i * i);
    for (char *c = s; *c; ++c) h = h * 33 + *c;
    printf("st_mix %d: %08x\n", n, h);
    return 0;
}
