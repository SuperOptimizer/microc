// warning: a local variable is read here before anything is stored in it [-Wuninitialized]
// flags: -std=c23 -O2 -Wall
int g(int);
int f(int s) { int x; if (s) return g(x); return 0; }
