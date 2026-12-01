/* A block that is freed is the next one malloc gives for the same size. For 17 to 24 bytes it was not: such a block
   is carved as 32 bytes and went to the list of 32 when freed, while malloc looked at the (always empty) list of
   24, so a program that allocated and freed such blocks over and over grew without bound (llvm-test-suite
   Shootout/objinst.c: 3.3 GB, 1.4 MB with glibc). */
#include <stdio.h>
#include <stdlib.h>
int main(void)
{
    int sz, i, bad = 0;
    for (sz = 1; sz <= 300; sz++) {
        void *first = 0, *p = 0;
        for (i = 0; i < 50; i++) {
            p = malloc(sz);
            if (!i)
                first = p;
            free(p);
        }
        if (p != first)
            bad++, printf("%d bytes: not reused\n", sz);
    }
    printf("%d\n", bad);
    return 0;
}
