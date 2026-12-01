#include "basic.h"
int lib_counter = 5;
int lib_array[8] = {1, 2, 3, 4, 5, 6, 7, 8};
const char *lib_string = "from the library";
long lib_big[4096];
static int hidden_state = 3;
int lib_add(int a, int b) { return a + b; }
int lib_sub(int a, int b) { return a - b; }
int lib_get_counter(void) { return lib_counter; }
void lib_set_counter(int v) { lib_counter = v; }
int *lib_counter_addr(void) { return &lib_counter; }
int (*lib_add_addr(void))(int, int) { return lib_add; }
int lib_call_main(int x) { return from_main(x) + hidden_state; }
long lib_sum_big(void)
{
    long s = 0;
    int k;
    for (k = 0; k < 4096; k++)
        s += lib_big[k];
    return s;
}
