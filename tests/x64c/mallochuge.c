/* malloc of a size that no object can have fails: the size with its header wrapped around, and malloc((size_t)-1)
   returned a block of a few bytes (so did posix_memalign and realloc; gcc.dg/torture pr60092.c: posix_memalign
   must leave the pointer alone when it fails). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
int main(void)
{
    void *keep = &keep, *p = keep, *q = malloc(100);
    int r = posix_memalign(&p, sizeof(void *), (size_t)-1);
    printf("%d %d ", r == ENOMEM, p == keep);
    printf("%d %d %d ", malloc((size_t)-1) == 0, malloc((size_t)-40) == 0, calloc((size_t)1 << 40, (size_t)1 << 40) == 0);
    printf("%d %d\n", realloc(q, (size_t)-64) == 0, q != 0);
    free(q);
    return 0;
}
