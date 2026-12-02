// error: assignment makes an integer from a pointer without a cast
long f(char *s) { long x; x = s; return x; }
