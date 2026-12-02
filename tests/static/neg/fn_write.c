/* error: call of 'poke' is not a constant expression */
/* note: a write to the constant object 'T'; in poke */
constexpr int T[2] = {1, 2};
constexpr int poke(int v) { int *p = (int *)T; p[1] = v; return v; }
static_assert(poke(1));
