// ok
int printf(const char *, ...);
int sscanf(const char *, const char *, ...);
void f(long a, unsigned long z, int i, char c, short h, float fl, double d, char *s, void *p, long double ld) {
    char b[8]; int x; double y;
    printf("%ld %zu %d %c %hd %f %f %s %p %Lf %*d %.*f %% %lld %5.2e\n", a, z, i, c, h, fl, d, s, p, ld, i, i, i, d, (long long)a, d);
    sscanf(s, "%d %lf %7s %*d %[^,] %c", &x, &y, b, b, b);
}
