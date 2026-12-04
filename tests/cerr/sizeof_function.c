// ok
/* sizeof of a function is 1 (GNU C), as gcc and clang give it without a word under -std=c23: curl's typecheck-gcc.h
   takes it in every curl_easy_setopt call */
int g(void);
unsigned long f(void) { return sizeof g; }
