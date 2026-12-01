#!/bin/sh
# ctime.sh MCC [SECONDS]: compile time must stay linear in the size of a function. A generated function of a shape
# that took minutes at -O2 must compile within SECONDS (default 60; it takes about a second):
#   chain: 3000 calls through a macro that checks the argument's type by the option's number, as curl's
#          curl_easy_setopt is with typecheck-gcc.h (tool_operate.c's config2setopts: 88000 blocks, a third of
#          them threaded; the uses of a value and the dominators were found again for each, 348 s there)
# Run by hand or from a gate: sh tests/ctime.sh build/stage0/mcc
MCC=${1:-build/stage0/mcc}; LIM=${2:-60}
D=build/test/ctime; mkdir -p $D
{
    echo 'int set(int k, ...); void e1(void), e2(void), e3(void), e4(void);'
    echo '#define T(x, t) __builtin_types_compatible_p(__typeof__(x), t)'
    echo '#define INTS(x) (T(x, long) || T(x, signed long) || T(x, unsigned long) || T(x, int) || T(x, signed int) || \\'
    echo '  T(x, unsigned int) || T(x, short) || T(x, signed short) || T(x, unsigned short) || T(x, char) || \\'
    echo '  T(x, signed char) || T(x, unsigned char))'
    echo '#define PTRS(x) (T(x, char *) || T(x, const char *) || T(x, void *) || T(x, const void *) || T(x, char []) || \\'
    echo '  T(x, signed char *) || T(x, unsigned char *) || T(x, const signed char *) || T(x, const unsigned char *))'
    echo '#define SET(k, v) (__extension__({ int o_ = (k); if (__builtin_constant_p(o_)) { \\'
    echo '  if (0 < o_ && o_ < 10000) if (!INTS(v)) e1(); \\'
    echo '  if (10000 <= o_ && o_ < 20000) if (!PTRS(v)) e2(); \\'
    echo '  if (o_ == 20011 || o_ == 20012 || o_ == 20079 || o_ == 20208) if (!PTRS(v) && !INTS(v)) e3(); \\'
    echo '  if (30000 <= o_ && o_ < 40000) if (!T(v, long long) && !T(v, long)) e4(); } set(o_, v); }))'
    echo 'int chain(long *p, char **q, int n) { int r = 0;'
    k=0
    while [ $k -lt 1500 ]; do
        echo "  if (n > $k) { r = SET($((k * 7 % 20000 + 1)), p[$((k % 50))]); if (r) goto out; }"
        echo "  r = SET($((k * 13 % 20000 + 10001)), q[$((k % 50))]); if (r) goto out;"
        k=$((k + 1))
    done
    echo 'out: return r; }'
} > $D/chain.c
fail=0
for t in chain; do
    if timeout $LIM $MCC --target=x86_64-linux-gnu -O2 -c $D/$t.c -o $D/$t.o; then
        echo "ok ctime/$t"
    else
        echo "FAIL: ctime/$t (not compiled within $LIM s)"; fail=1
    fi
done
exit $fail
