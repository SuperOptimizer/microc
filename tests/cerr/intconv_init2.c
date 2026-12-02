// error: initializer makes a pointer from an integer without a cast
int *f(int a) { int *p = a; return p; }
