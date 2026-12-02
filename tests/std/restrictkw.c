int f(int *restrict p) { return *p; }
int main(void) { int v = 0; return f(&v); }
