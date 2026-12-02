// error: initializer discards 'const' from what the pointer points to
struct s { int a; };
int f(const struct s *c) { struct s *m = c; return m->a; }
