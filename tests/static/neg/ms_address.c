/* error: 'f' has a [[mcc::static]] parameter: it can be called or launched, but has no address */
int f(int s [[mcc::static]], int a) { return a + s; }
int (*p)(int, int) = f;
