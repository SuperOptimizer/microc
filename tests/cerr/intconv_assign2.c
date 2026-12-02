// error: assignment makes a pointer from an integer without a cast
char *f(int a) { char *p; p = a + 1; return p; }
