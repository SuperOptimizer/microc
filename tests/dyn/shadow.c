/* the address space of a program: "shadow" if ASan's shadow (from 0x7fff8000) is mapped in it, else "none"; with an
   argument, a heap overflow by one byte (which a program built with -fsanitize=address must report) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    char l[512];
    int sh = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (argc > 1) {
        char *volatile p = (char *)malloc(16);
        p[16] = 1;
        free(p);
    }
    while (f && fgets(l, sizeof l, f))
        if (!strncmp(l, "7fff8000-", 9))
            sh = 1;
    if (f)
        fclose(f);
    printf("%s\n", sh ? "shadow" : "none");
    return 0;
}
