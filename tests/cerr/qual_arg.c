// error: argument discards 'const' from what the pointer points to
void take(int *p);
constexpr int T[2] = {1, 2};
void f(void) { take(T); }
