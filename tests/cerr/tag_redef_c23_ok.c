// ok
/* C23 6.7.2.3p4: a tag defined again in one scope with the same members is the same type */
struct s { int a; struct s *next; char c : 3; };
struct s { int a; struct s *next; char c : 3; };
union u { int i; float f; };
union u { int i; float f; };
enum e { E1, E2 = 5 };
enum e { E1, E2 = 5 };
int take(struct s *p) { return p->a + E2; }
int f(void) { struct s v = { 1, 0, 1 }; union u w = { 2 }; return take(&v) + w.i; }
