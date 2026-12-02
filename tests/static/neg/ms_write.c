/* error: assignment to a const object */
/* note: in the instance of 'f' for s = 3 */
int f(int s [[mcc::static]], int a) { s = a; return s; }
int g(void) { return f(3, 1); }
