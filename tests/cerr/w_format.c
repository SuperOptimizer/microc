// warning: printf: argument 2: the format's %d wants a 32-bit integer, the argument is a 64-bit integer [-Wformat]
int printf(const char *, ...);
void f(long a) { printf("%d\n", a); }
