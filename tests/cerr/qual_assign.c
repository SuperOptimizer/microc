// error: assignment discards 'const' from what the pointer points to
void f(const char *s) { char *t; t = s; *t = 0; }
