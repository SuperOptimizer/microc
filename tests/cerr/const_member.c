// error: assignment to a const object
struct s { int a; int b[2]; };
void f(const struct s *p) { p->b[1] = 3; }
