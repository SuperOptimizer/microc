// ok
[[noreturn]] void die(void);
_Noreturn void die2(void);
int a(int x) { if (x) return 1; die(); }
int b(int x) { if (x) return 1; die2(); }
int c(int x) { for (;;) if (x) return 1; }
int d(int x) { switch (x) { case 0: return 1; default: return 2; } }
int e(int x) { if (x) return 1; __builtin_unreachable(); }
int main(void) { }
