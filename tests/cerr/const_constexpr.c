// error: assignment to a const object
constexpr int T[2] = {1, 2};
void f(void) { T[0] = 3; }
