// ok
// flags: -std=c23 -Wno-unused-result
[[nodiscard]] int f(void);
void g(void) { f(); }
