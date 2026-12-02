/* error: the [[mcc::static]] parameter of 'f' must be a number, or a structure or array of numbers, passed by value (no pointers) */
typedef struct { int *p; } row;
int f(const row s [[mcc::static]], int x) { return x; }
