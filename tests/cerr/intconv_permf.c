// warning: argument makes a pointer from an integer without a cast
// flags: -std=c23 -fpermissive
void g(int *);
void f(int a) { g(a); }
