/* "extern int a[10]; int a[] = { 12, 34 };" defines ten elements: the size said by an earlier declaration holds
   (tcc tests2 36_array_initialisers.c: the object was two elements long, and a[2] onwards were whatever followed). */
#include <stdio.h>
extern int a[10];
extern const char name[8];
int before = 7;
int a[] = { 12, 34, };
int after = 9;
const char name[] = "ab";
int tail = 11;
int main(void)
{
    int i, s = 0;
    for (i = 0; i < 10; i++)
        s += a[i];
    printf("%d %d %d %d %d\n", (int)sizeof a, s, (int)sizeof name, name[7], before + after + tail);
    return 0;
}
