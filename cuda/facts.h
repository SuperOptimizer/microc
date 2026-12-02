/* facts.h: what the compiler took every launch of a kernel to have in common (a [[mcc::static]] instance; src/ptx.c
   writes the line "// mcuda-facts MASK: grid X Y Z block X Y Z shared N" between the kernel's parameters and its
   body, and has put those numbers into its code), read from the module's text and held against a launch. Both run
   times (rt.c, hw/mod.c) stop the program at a launch that differs: the kernel's code is not right for it.
   The text is that of the module that DEFINES the kernel, as the compiler wrote it: a text put in its place by
   MCUDA_SUBST, or a variant made by MCUDA_SPEC, is not read for facts (they are a developer's tools). */
#ifndef MCUDA_FACTS_H
#define MCUDA_FACTS_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MCUDA_FACTS_READ /* (each file that includes this says which of the two it uses) */
/* The mask of kernel's facts in the plain text ptx (bit 0-2 grid x y z, 3-5 block x y z, 6 shared bytes), the
   numbers in v; 0: it has none. A facts line that cannot be read stops the program: the numbers are in the code. */
static int mcuda_facts(const char *ptx, const char *kernel, unsigned v[7])
{
    size_t n = strlen(kernel);
    const char *p = ptx;
    if (!ptx || !*ptx)
        return 0; /* (no text, or one still packed: its first byte is 0) */
    while ((p = strstr(p, ".entry ")) != 0) {
        const char *q, *b, *c;
        unsigned m = 0;
        p += 7;
        if (strncmp(p, kernel, n) != 0 || (p[n] != '(' && p[n] != ' ' && p[n] != '\n'))
            continue;
        for (q = p + n; *q && *q != '{' && *q != ';'; q++)
            if (q[0] == '/' && q[1] == '/') /* (a comment: to the end of its line) */
                while (q[1] && q[1] != '\n')
                    q++;
        if (*q != '{')
            continue; /* a declaration */
        for (b = p, c = 0; b < q; b++)
            if (*b == '/' && !strncmp(b, "// mcuda-facts ", 15))
                c = b;
        if (!c)
            return 0;
        if (sscanf(c + 15, "%u: grid %u %u %u block %u %u %u shared %u", &m, v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6) != 8) {
            fprintf(stderr, "mcuda: fatal: kernel %s: its launch facts cannot be read (\"%.60s\"); stopping\n", kernel, c);
            fflush(stderr);
            abort();
        }
        return (int)(m & 127);
    }
    return 0;
}

#endif

#ifdef MCUDA_FACTS_HOLD
/* Stops the program when the launch is not what the kernel was compiled for. */
static void mcuda_facts_hold(const char *kernel, int mask, const unsigned v[7], const unsigned grid[3], const unsigned block[3],
                             unsigned long shared_bytes)
{
    int k, bad = 0;
    for (k = 0; k < 3; k++)
        bad |= ((mask >> k & 1) && grid[k] != v[k]) || ((mask >> (3 + k) & 1) && block[k] != v[3 + k]);
    bad |= (mask >> 6 & 1) && shared_bytes != v[6];
    if (!bad)
        return;
    fprintf(stderr, "mcuda: fatal: kernel %s is launched with grid %u %u %u, block %u %u %u, %lu bytes of shared memory, but was "
            "compiled for", kernel, grid[0], grid[1], grid[2], block[0], block[1], block[2], shared_bytes);
    for (k = 0; k < 7; k++)
        if (mask >> k & 1)
            fprintf(stderr, " %s %u", k == 6 ? "shared" : k == 0 ? "grid x" : k == 1 ? "grid y" : k == 2 ? "grid z" :
                    k == 3 ? "block x" : k == 4 ? "block y" : "block z", v[k]);
    fprintf(stderr, " (the launch facts of a [[mcc::static]] kernel: the row at the launch must be the same each time it is read); "
            "stopping\n");
    fflush(stderr);
    abort();
}
#endif
#endif
