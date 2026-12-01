/* #pragma push_macro / pop_macro (GNU, Microsoft): c-testsuite 00206.c, gcc.c-torture pushpop_macro.c */
#define pop_macro foobar1
#define push_macro foobar2
#define V 1
#pragma push_macro("V")
#undef V
#define V 2
#pragma push_macro("V")
#undef V
int a = V + 3;
#pragma pop_macro("V")
int b = V;
#pragma pop_macro("V")
int c = V;
#pragma push_macro("W")
#define W 7
int d = W;
#pragma pop_macro("W")
int e = W;
