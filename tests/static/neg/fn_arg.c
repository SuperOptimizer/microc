/* error: call of 'sq' is not a constant expression */
/* note: an argument that is not a constant expression */
constexpr int sq(int x) { return x * x; }
int f(int n) { int a[3]; switch (n) { case sq(n): return 1; } return a[0]; }
