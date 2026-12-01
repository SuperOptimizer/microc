#ifndef _FTW_H
#define _FTW_H
/* File tree walks (POSIX ftw / nftw; libc/linux/src/ftw.c) */
#include <sys/stat.h>

#define FTW_F 0   /* a file */
#define FTW_D 1   /* a directory, before its entries */
#define FTW_DNR 2 /* a directory that could not be read */
#define FTW_NS 3  /* stat failed */
#define FTW_SL 4  /* a symbolic link (FTW_PHYS) */
#define FTW_DP 5  /* a directory, after its entries (FTW_DEPTH) */
#define FTW_SLN 6 /* a symbolic link to nothing */

#define FTW_PHYS 1  /* links are not followed */
#define FTW_MOUNT 2 /* the walk stays on one file system */
#define FTW_CHDIR 4 /* (taken, not done: the walk never changes directory) */
#define FTW_DEPTH 8 /* a directory's entries before the directory */

struct FTW {
    int base;  /* where the name starts in the path */
    int level; /* 0 for the root */
};

int ftw(const char *path, int (*fn)(const char *, const struct stat *, int), int fds);
int nftw(const char *path, int (*fn)(const char *, const struct stat *, int, struct FTW *), int fds, int flags);
#endif
