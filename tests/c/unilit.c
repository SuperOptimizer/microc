/* C11 string and character literals: u"..." (char16_t, UTF-16), U"..." (char32_t), u8"...", and L"..." read as
   UTF-8 into one wchar_t a character; \u and \U name characters; an array of wchar_t, char16_t or char32_t takes
   a string of its kind as its value (c-testsuite 00220.c, tcc tests2 35_sizeof.c, 97_utf8_string_literal.c:
   "invalid initializer"; u"..." was an undeclared u). The expected output is gcc's. */
#include <stdio.h>
#include <string.h>
typedef __WCHAR_TYPE__ wchar_t;
typedef unsigned short c16;
typedef unsigned int c32;
wchar_t gw[] = L"hié€";
c16 g16[] = u"a€\U0001F600z";
c32 g32[] = U"a€\U0001F600z";
char g8[] = u8"a€" "é";
struct W { int n; wchar_t s[8]; c16 t[4]; } gs = { 1, L"ab" L"c", u"xy" };
int main(void)
{
    wchar_t lw[] = L"你好" "x";
    const c32 *p = U"\x41\101" "é";
    const char *n = "éé\xe9";
    int i;
    printf("%d %d %d %d %d\n", (int)sizeof gw, (int)sizeof g16, (int)sizeof g32, (int)sizeof g8, (int)sizeof lw);
    for (i = 0; i < 5; i++) printf("%x ", (unsigned)gw[i]);
    for (i = 0; i < 6; i++) printf("%x ", g16[i]);
    for (i = 0; i < 5; i++) printf("%x ", g32[i]);
    printf("\n");
    for (i = 0; g8[i]; i++) printf("%x ", (unsigned char)g8[i]);
    for (i = 0; lw[i]; i++) printf("%x ", (unsigned)lw[i]);
    for (i = 0; p[i]; i++) printf("%x ", p[i]);
    for (i = 0; n[i]; i++) printf("%x ", (unsigned char)n[i]);
    printf("\n%x %x %x %x %d %d %d\n", (unsigned)L'€', (unsigned)u'é', (unsigned)U'\U0001F600', 'a', (int)sizeof(u'a'), (int)sizeof(U'a'), (int)sizeof(L'a'));
    printf("%d %x %x %x %x\n", gs.n, (unsigned)gs.s[2], (unsigned)gs.s[3], gs.t[1], gs.t[2]);
    printf("%d %d\n", (int)sizeof(u"ab"), (int)sizeof(U"ab" "c"));
    return 0;
}
