#ifndef _UCHAR_H
#define _UCHAR_H
#include <stddef.h>
#include <wchar.h>
typedef __CHAR16_TYPE__ char16_t;
typedef __CHAR32_TYPE__ char32_t;
#if __STDC_VERSION__ >= 202311L
typedef unsigned char char8_t;
#endif
#endif
