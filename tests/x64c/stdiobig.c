/* fwrite of blocks larger than the buffer goes straight to the file after what the buffer holds (it went through the
   4 KB buffer, a system call per 4 KB): small and large writes mixed, around the size of the buffer, a seek back and a
   write over, a seek to the end, then all of it read back */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void)
{
    static char big[200000], back[700000], want[700000];
    size_t w = 0;
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + i / 251);
    FILE *f = tmpfile();
    for (int r = 0; r < 3; r++) {
        fputs("head", f); memcpy(want + w, "head", 4); w += 4;
        size_t n = r == 0 ? 4096 : r == 1 ? 4095 : sizeof big;
        fwrite(big, 1, n, f); memcpy(want + w, big, n); w += n;
        fputc('x', f); want[w++] = 'x';
    }
    fseek(f, 2, SEEK_SET); fwrite("ZZ", 1, 2, f); want[2] = want[3] = 'Z';
    fseek(f, 0, SEEK_END); fwrite(big, 1, 5000, f); memcpy(want + w, big, 5000); w += 5000;
    rewind(f);
    size_t got = fread(back, 1, sizeof back, f);
    fclose(f);
    printf("%s %zu\n", got == w && !memcmp(back, want, w) ? "same" : "DIFFERENT", got);
    return 0;
}
