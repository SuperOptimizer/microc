/* Weak references: a function nothing defines is null and is not called; one a shared object defines is found. */
#include <stdio.h>
extern int absent_fn(void) __attribute__((weak));
extern int present_fn(void) __attribute__((weak));
extern int absent_var __attribute__((weak));
int lib_absent_seen(void);
int main(void)
{
    printf("absent function: %s\n", absent_fn ? "there" : "null");
    printf("present function: %s %d\n", present_fn ? "there" : "null", present_fn ? present_fn() : -1);
    printf("absent variable: %s\n", &absent_var ? "there" : "null");
    printf("in the library: %d\n", lib_absent_seen());
    return 0;
}
