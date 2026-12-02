// warning: initializer makes an integer from a pointer without a cast
// flags: -std=c23 -Wno-error=int-conversion
int f(int *p) { int x = p; return x; }
