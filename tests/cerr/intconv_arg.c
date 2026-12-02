// error: argument makes a pointer from an integer without a cast
void g(int *);
void f(int a) { g(a); }
