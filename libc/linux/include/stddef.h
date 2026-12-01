#ifndef _STDDEF_H
#define _STDDEF_H
typedef unsigned long size_t;
typedef long ptrdiff_t;
#ifdef __x86_64__
typedef int wchar_t;
#else
typedef unsigned int wchar_t;
#endif
typedef struct { long long __max_align_ll; long double __max_align_ld __attribute__((aligned(16))); } max_align_t; /* C11 */
#define NULL ((void *)0)
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
