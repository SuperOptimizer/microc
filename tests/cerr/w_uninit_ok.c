// ok
// flags: -std=c23 -O2 -Wall
int g(int);
int f(int s) { int x, y; if (s) x = 1; for (int i = 0; i < s; i++) { if (i) g(y); y = i; } (void)x; return s ? x : 0; }
