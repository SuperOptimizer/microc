/* error: static assertion failed */
/* note: in the instance of 'f' for s = {.ci = 48} */
typedef struct { int ci; } row;
constexpr row T[2] = {{32}, {48}};
int f(const row s [[mcc::static]], int x) { static_assert(s.ci % 32 == 0); return x + s.ci; }
int g(int j) { return f(T[j], 1); }
