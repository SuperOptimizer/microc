/* remove(): a file, an empty directory (rmdir, not unlink's EISDIR), a directory that is not empty (refused, and still
   there), a name that is not there */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    char d[64], f[96], sub[96];
    struct stat st;
    FILE *fp;
    int r;
    sprintf(d, "removedir.%ld.d", (long)getpid());
    sprintf(f, "%s/file", d);
    sprintf(sub, "%s/sub", d);
    if (mkdir(d, 0777) || mkdir(sub, 0777) || !(fp = fopen(f, "w")))
        return puts("cannot make the tree"), 1;
    fclose(fp);
    errno = 0;
    r = remove(d);
    printf("full directory: %d %s, still there %d\n", r, errno == ENOTEMPTY || errno == EEXIST ? "ENOTEMPTY" : strerror(errno), stat(d, &st) == 0);
    printf("file: %d, gone %d\n", remove(f), stat(f, &st) != 0);
    printf("empty directory: %d, gone %d\n", remove(sub), stat(sub, &st) != 0);
    errno = 0;
    r = remove(f);
    printf("missing: %d %s\n", r, errno == ENOENT ? "ENOENT" : strerror(errno));
    printf("the directory itself: %d, gone %d\n", remove(d), stat(d, &st) != 0);
    return 0;
}
