// error: initializer makes an integer from a pointer without a cast
int f(int *p) { int x = p; return x; }
