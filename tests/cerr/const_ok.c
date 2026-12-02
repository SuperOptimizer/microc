// ok
/* what is not const stays assignable: through a pointer to const (the pointer), the pointee of a const pointer, a
   member beside a const one, a copy of a const value, a string's own characters, a cast-away */
struct s { int a; const int c; };
char buf[4];
int f(const int *p, int *const q, struct s *r, const struct s *cs)
{
    int x = *p, y = cs->c;
    const int k = x + 1;
    char *t = "abc";
    p = q;
    *q = k;
    r->a = y;
    x++;
    y -= 2;
    buf[0] = t[0];
    *(int *)p = 3;
    ((struct s *)cs)->a = 4;
    return x + y;
}
