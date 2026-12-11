// warning: conditional expression of pointers to different types
void *f(int c, int *p, float *q) { return c ? p : q; }
