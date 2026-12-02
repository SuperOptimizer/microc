/* error: call of 'use' is not a constant expression */
/* note: a read of an object whose function has returned; in use */
constexpr int *leak(int x) { int l = x; int *p = &l; return p; }
constexpr int use(int x) { return *leak(x); }
static_assert(use(1));
