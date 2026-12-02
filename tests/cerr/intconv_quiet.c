// ok
// flags: -std=c23 -Wno-int-conversion
int f(int *p) { int x = p; return x; }
