/* asanshim.c: what cuda/ takes from mcc's own C library, for cuda/tests/asanrt.sh (the run time built against the system's) */
#include <unistd.h>
#include <sys/syscall.h>
#include <xmmintrin.h>
typedef unsigned long u64;
static u64 swap_rm(u64 r) { return (r >> 1 & 1) | (r & 1) << 1; }
u64 __math_getfpcr(void) { return swap_rm(_mm_getcsr() >> 13 & 3) << 22; }
void __math_setfpcr(u64 v) { _mm_setcsr((_mm_getcsr() & ~0x6000U) | (unsigned)(swap_rm(v >> 22 & 3) << 13)); }
long __syscall(long n, long a, long b, long c, long d, long e, long f) { return syscall(n, a, b, c, d, e, f); }
