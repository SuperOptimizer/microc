/* What is declared and evaluated around builtins: "__builtin_abort ()" and the other library functions under
   __builtin_ names need no header (347 of gcc.c-torture/execute's tests were refused under -std=c99 and later:
   "call to undeclared function 'abort'"); the further arguments of __builtin_expect and the arguments of
   __builtin_prefetch are evaluated (pr85156.c, builtin-prefetch-4.c). No #include here on purpose. */
int g1 = 1, g2 = 1;
__attribute__((noinline)) int ex(int z)
{
    if (__builtin_expect(g1 ? g2 == 0 : 0, z++))
        return 7;
    return z;
}
__attribute__((noinline)) int pf(int *p)
{
    int *q = 0;
    __builtin_prefetch((q = p), 0, 0);
    return q == p;
}
int main(void)
{
    int a = 0;
    char buf[16];
    __builtin_memcpy(buf, "abc", 4);
    if (__builtin_strcmp(buf, "abc") != 0 || __builtin_memcmp(buf, "abd", 3) >= 0 || __builtin_strlen(buf) != 3 || __builtin_abs(-3) != 3)
        __builtin_abort();
    __builtin_printf("%d %d\n", ex(10), pf(&a));
    __builtin_puts(buf);
    if (a)
        __builtin_exit(3);
    return 0;
}
