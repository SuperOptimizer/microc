// warning: argument discards
// flags: -std=c23 -Wno-error=discarded-qualifiers
void take(int *p);
void f(const int *p) { take(p); }
