// error: initializer discards 'const' from what the pointer points to
struct s { int a[4]; };
int f(const struct s *c) { int *m = c->a; return m[0]; }
