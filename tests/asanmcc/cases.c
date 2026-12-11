/* tests/asanmcc.sh: case N does one bad access; with no argument the program does only good ones */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile int sink;
__attribute__((noinline)) static int at(int *p, int i) { return p[i]; }
__attribute__((noinline)) static void put(char *p, int i, char v) { p[i] = v; }

int main(int argc, char **argv)
{
    int c = argc > 1 ? atoi(argv[1]) : 0, k;
    int *a = malloc(10 * sizeof(int));
    char buf[13], *s;
    for (k = 0; k < 10; k++)
        a[k] = k;
    memset(buf, 'x', sizeof buf);
    buf[12] = 0;
    switch (c) {
    case 0: /* the good ones */
        sink = at(a, 9) + (int)strlen(buf);
        s = malloc(5);
        strcpy(s, "abcd");
        s = realloc(s, 100);
        sink += s[3];
        free(s);
        s = aligned_alloc(64, 100);
        s[99] = 1;
        free(s);
        s = calloc(3, 7);
        sink += s[20];
        free(s);
        free(a);
        printf("clean\n");
        return 0;
    case 1: sink = at(a, 10); break;             /* heap-buffer-overflow READ 4, right */
    case 2: sink = at(a, -1); break;             /* heap-buffer-overflow, left */
    case 3: free(a); sink = at(a, 3); break;     /* heap-use-after-free */
    case 4: free(a); free(a); break;             /* double-free */
    case 5: put(buf, 13, 1); break;              /* stack-buffer-overflow WRITE 1 */
    case 6: s = malloc(4); memcpy(s, "abcde", 5); break; /* heap overflow through memcpy */
    case 7: s = malloc(4); strcpy(s, "abcd"); break;     /* strcpy one past */
    case 8: s = malloc(3); sink = (int)strlen(memcpy(s, "abc", 3)); break; /* strlen with no NUL */
    case 9: s = aligned_alloc(64, 100); put(s, 100, 1); break; /* aligned block, right */
    }
    printf("not caught\n");
    return 0;
}
