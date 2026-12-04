// ok
int f(int x) { register int a = x, b; int c = 2; int *p = &c; b = a + 1; return b + *p; }
