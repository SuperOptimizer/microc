// error: argument makes an integer from a pointer without a cast
void g(int);
void f(int *p) { g(p); }
