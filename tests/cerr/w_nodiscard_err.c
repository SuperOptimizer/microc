// error: declared nodiscard is discarded [-Werror=unused-result]
// flags: -std=c23 -Werror=unused-result
[[nodiscard]] int f(void);
void g(void) { f(); }
