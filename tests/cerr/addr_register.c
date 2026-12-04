// error: address of a register variable requested
int f(void) { register int a = 1; int *p = &a; return *p; }
