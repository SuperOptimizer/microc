// error: initializer makes an integer from a pointer without a cast
/* recon's h5.c: the struct gained int fields before the pointer, and a positional initializer put the pointer into an int */
typedef struct { void *D; int lay, cls; const unsigned char *base; } T;
int f(const unsigned char *b) { T t = {0, -1, b}; return t.cls; }
