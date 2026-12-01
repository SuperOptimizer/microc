/* Constructors and destructors of a program and three shared objects: a needs b and c, b needs c. Each object's
   constructors run after those of what it needs, the program's last; destructors the other way round, after the
   functions given to atexit. */
#include <stdio.h>
#include <stdlib.h>
void say(const char *what);
int a_value(void);
static void bye1(void) { say("atexit 1"); }
static void bye2(void) { say("atexit 2"); }
__attribute__((constructor)) static void main_ctor(void) { say("ctor main"); }
__attribute__((destructor)) static void main_dtor(void) { say("dtor main"); }
int main(void)
{
    say("main");
    atexit(bye1);
    atexit(bye2);
    printf("a_value %d\n", a_value());
    return 0;
}
