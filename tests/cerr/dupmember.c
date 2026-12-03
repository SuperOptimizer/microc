// error: duplicate member 'reach'
/* two members of one name (C23 6.7.2.1): they aliased, a read of either found the first */
struct s {
    int reach;
    double reach;
};
int f(struct s *p) { return p->reach; }
