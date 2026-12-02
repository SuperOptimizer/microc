/* error: call of 'u' is not a constant expression */
/* note: a read of an object that has no value yet (byte 4 of it); in u */
constexpr int u(int n) { int t[2]; t[0] = n; return t[0] + t[1]; }
static_assert(u(1));
