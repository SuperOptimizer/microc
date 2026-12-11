// warning: an implicit conversion of a 64-bit integer to a 32-bit one, which may lose its value [-Wshorten-64-to-32]
// flags: -std=c23 -Wconversion
int f(long a) { return a; }
