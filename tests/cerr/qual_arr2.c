// error: initializer discards 'const' from what the pointer points to
typedef struct { double m[3][4]; } raff;
double g(const raff *a) { double (*m)[4] = a->m; return m[1][1]; }
