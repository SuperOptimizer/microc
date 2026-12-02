/* error: call of 'f' is not a constant expression */
/* note: a call of 'other', which is not a constexpr function; in f */
int other(int);
constexpr int f(int x) { return other(x) + 1; }
static_assert(f(1));
