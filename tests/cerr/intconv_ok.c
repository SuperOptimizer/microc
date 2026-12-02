// ok
#define NULL ((void *)0)
void g(int *);
int *f(int *q, const char *s) {
    int *p = 0, *r = NULL, *t = nullptr, *u = (int *)0, *w = 1 - 1;
    _Bool b = q, c;
    long i = (long)q;
    enum { Z };
    c = s;
    p = 0; r = (void *)0; t = Z; g(0); g(NULL);
    (void)b; (void)c; (void)i; (void)u; (void)w; (void)r; (void)t;
    return p ? p : 0;
}
static int *z = 0;
int *zz(void) { return z; }
