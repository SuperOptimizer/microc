/* A program and one shared object: calls both ways, the object's data read and written from the program (which
   holds the copy when it is not position-independent), a function's address the same on both sides. */
#include <stdio.h>
#include "basic.h"

int from_main(int x) { return x * 2; }
int (*table[2])(int, int) = {lib_add, lib_sub}; /* addresses in data */
int *counter_ptr = &lib_counter;
static const char *const names[] = {"add", "sub"};

int main(void)
{
    int k;
    printf("counter %d\n", lib_counter);
    lib_counter += 10;
    printf("after += 10: main %d lib %d\n", lib_counter, lib_get_counter());
    lib_set_counter(77);
    printf("after set: main %d lib %d ptr %d\n", lib_counter, lib_get_counter(), *counter_ptr);
    printf("same object: %d %d\n", lib_counter_addr() == &lib_counter, counter_ptr == &lib_counter);
    for (k = 0; k < 2; k++)
        printf("%s %d\n", names[k], table[k](30, 12));
    printf("same function: %d %d\n", lib_add_addr() == lib_add, table[0] == lib_add);
    printf("callback %d\n", lib_call_main(21));
    printf("array %d %d %d string %s\n", lib_array[0], lib_array[3], lib_array[7], lib_string);
    printf("big %ld\n", lib_sum_big());
    lib_big[1000] = 5;
    printf("big %ld\n", lib_sum_big());
    return lib_counter == 77 ? 0 : 1;
}
