// ok
// flags: -std=c23 -Wno-discarded-qualifiers
void take(int *p);
void f(const int *p) { take(p); }
