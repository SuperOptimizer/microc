// warning: declared nodiscard is discarded [-Wunused-result]
[[nodiscard]] int f(void);
int g(void) { int x; f(); x = f(); (void)f(); return x; }
