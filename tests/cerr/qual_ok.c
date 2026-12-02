// ok
/* what keeps or adds const, a cast, the null pointer and string literals (arrays of plain char in C) are all fine */
#include <stddef.h>
void take(int *p);
void look(const int *p);
const void *any(const void *p, void *q, int c) { return c ? p : q; }
char *find(const char *s, int c)
{
    const char *t = s;
    char *lit = "abc";
    int x = 0, *px = &x;
    const int *cp = px;
    void *v = px;
    const void *cv = cp;
    look(px);
    look(cp);
    take((int *)cp);
    take(NULL);
    take(0);
    cv = v;
    px = v;
    (void)lit; (void)cv;
    while (*t && *t != c)
        t++;
    return (char *)t;
}
