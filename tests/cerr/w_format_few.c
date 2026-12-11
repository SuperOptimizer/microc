// warning: printf: the format wants more arguments than there are [-Wformat]
int printf(const char *, ...);
void f(void) { printf("%d %s\n", 1); }
