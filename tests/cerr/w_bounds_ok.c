// ok
int *f(int (*q)[4]) { static int a[4]; int *e = &a[4]; for (int i = 0; i < 5; i++) if (i < 4) a[i] = 1; (void)q; return e; }
