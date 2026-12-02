/* error: [[mcc::static]] is for the first parameter of a function */
int f(int a, int s [[mcc::static]]) { return a + s; }
