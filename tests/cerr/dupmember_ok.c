// ok
/* not duplicates: the same name in another structure, in a named member, unnamed bit-fields */
struct in { int a; int b; };
struct s {
    int a;
    struct in n;
    union { int x; float y; };
    struct { int a; } named;
    int : 3;
    int : 5;
};
int f(struct s *q) { return q->a + q->n.a + q->x + q->named.a; }
