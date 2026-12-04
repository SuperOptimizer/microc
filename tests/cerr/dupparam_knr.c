// error: redefinition of parameter 'a'
// flags: -std=gnu89
int f(a, a) int a; { return a; }
