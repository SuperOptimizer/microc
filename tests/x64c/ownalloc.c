/* A program with its own malloc, free, calloc, realloc, strlen and abs, linked against the C library. Static: the
   members of libc.a that are taken for other names define these too, and the program's are the ones (it was
   "duplicate symbol strlen"). Dynamic (tests/dyn.sh builds this file so): libc.so calls the program's allocator,
   so what strdup hands out is the program's to free (the library is linked -Bsymbolic-functions; the allocator is
   left out of that by name). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static char pool[1 << 16];
static size_t used;
static int nm, nf;
void *malloc(size_t n)
{
    char *p = pool + used;
    nm++;
    used += 16 + ((n + 15) & ~(size_t)15);
    if (used > sizeof pool)
        _exit(4);
    *(size_t *)(void *)p = n;
    return p + 16;
}
void free(void *p)
{
    if (!p)
        return;
    nf++;
    if ((char *)p < pool || (char *)p >= pool + sizeof pool) {
        write(2, "free of what the program did not allocate\n", 42);
        _exit(3);
    }
}
void *calloc(size_t a, size_t b)
{
    void *p = malloc(a * b);
    memset(p, 0, a * b);
    return p;
}
void *realloc(void *p, size_t n)
{
    void *q = malloc(n);
    if (p) {
        size_t o = *(size_t *)(void *)((char *)p - 16);
        memcpy(q, p, o < n ? o : n);
    }
    return q;
}
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n + 1000;
}
int abs(int x) { return x < 0 ? 100 - x : 100 + x; }
int main(int argc, char **argv)
{
    char *s = strdup("hello");
    int (*volatile pa)(int) = abs;
    size_t (*volatile pl)(const char *) = strlen;
    int before = nm;
    (void)argv;
    free(s);
    s = malloc(10);
    s = realloc(s, 100);
    free(s);
    printf("%d %d %d %d\n", pa(-argc), (int)pl("four"), before >= 1, nf);
    return 0;
}
