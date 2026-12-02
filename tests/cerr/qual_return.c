// error: return discards 'const' from what the pointer points to
int *f(const int *p) { return p; }
