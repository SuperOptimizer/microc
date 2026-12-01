#include <stdio.h>
static int ready;
void say(const char *what) { printf("%s\n", what); fflush(stdout); }
__attribute__((constructor)) static void c_ctor1(void) { ready = 100; say("ctor c 1"); }
__attribute__((constructor)) static void c_ctor2(void) { ready += 1; say("ctor c 2"); }
__attribute__((destructor)) static void c_dtor(void) { say("dtor c"); }
int c_value(void) { return ready; }
