/* error: 'f' has a [[mcc::static]] parameter: its definition must stand in this unit, before the call */
int f(int s [[mcc::static]], int a);
int g(void) { return f(3, 1); }
int f(int s [[mcc::static]], int a) { return s + a; }
