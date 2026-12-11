// warning: comparison of a signed and an unsigned integer: the signed one is taken as unsigned [-Wsign-compare]
// flags: -std=c23 -Wextra
int f(int s, unsigned u) { return s < u; }
