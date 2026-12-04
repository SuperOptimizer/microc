// ok
static int x;
extern int x;
static int f(void);
int f(void) { return x; }
extern int y;
int y = 1;
int g(void) { return f() + y; }
