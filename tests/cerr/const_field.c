// error: assignment to a const object
struct s { int a; const int c; };
void f(struct s *p) { p->a = 1; p->c = 2; }
