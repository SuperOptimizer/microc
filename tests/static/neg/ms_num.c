/* error: argument of [[mcc::static]] parameter 'n' of 'f' is neither a constant expression nor an element of a constexpr array */
int f(int n [[mcc::static]], int x) { return x + n; }
int g(int k) { return f(k, 1); }
