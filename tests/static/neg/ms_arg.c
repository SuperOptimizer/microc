/* error: argument of [[mcc::static]] parameter 's' of 'f' is neither a constant expression nor an element of a constexpr array */
typedef struct { int ci; } row;
int f(const row s [[mcc::static]], int x) { return x + s.ci; }
int g(row r) { return f(r, 1); }
