// error: duplicate member 'a'
/* a member of an anonymous structure inside an anonymous union is a member of the outer structure too */
struct s {
    int a;
    union {
        float b;
        struct {
            int c;
            char a;
        };
    };
};
int f(struct s *p) { return p->a; }
