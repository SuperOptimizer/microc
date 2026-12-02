/* error: call of 'f' is not a constant expression */
/* note: a write outside an object (at byte 32 of it); in f */
constexpr int f(int n) { int t[8]; for (int k = 0; k <= n; k++) t[k] = k; return t[n - 1]; }
static_assert(f(8) == 7);
