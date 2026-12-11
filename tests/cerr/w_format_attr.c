// warning: logf_: argument 2: the format's %d wants a 32-bit integer, the argument is a pointer [-Wformat]
void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void fail(const char *, ...) __attribute__((format(printf, 1, 2)));
int f(int x, char *s) { logf_("%d %s", x, s); logf_("%d", s); if (x) return 1; fail("%s", s); }
