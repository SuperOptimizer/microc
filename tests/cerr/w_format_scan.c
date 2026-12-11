// warning: sscanf: argument 3: the format's %f wants a pointer to a float, the argument points to a double [-Wformat]
int sscanf(const char *, const char *, ...);
void f(const char *s, double *d) { sscanf(s, "%f", d); }
