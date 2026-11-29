/* nftw over a small tree (pre- and post-order, FTW_PHYS links, the level and base of each entry), a tree removed by it, and
   posix_spawn with file actions (stdout into a file, a dup2) and an exec that fails */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int nf, nd, ndp, nsl, maxlev, bad;
static size_t rootlen;
static int cb(const char *p, const struct stat *st, int t, struct FTW *f)
{
    (void)st;
    if (strcmp(p + f->base, strrchr(p, '/') ? strrchr(p, '/') + 1 : p) != 0)
        bad++;
    if (f->level > maxlev)
        maxlev = f->level;
    if (t == FTW_F) nf++;
    else if (t == FTW_D) nd++;
    else if (t == FTW_DP) ndp++;
    else if (t == FTW_SL) nsl++;
    else bad++;
    return 0;
}
static int rm(const char *p, const struct stat *st, int t, struct FTW *f)
{
    (void)st, (void)f;
    return t == FTW_DP ? rmdir(p) : unlink(p);
}
static int stop(const char *p, const struct stat *st, int t, struct FTW *f)
{
    (void)p, (void)st, (void)t;
    return f->level == 2 ? 42 : 0;
}

int main(void)
{
    char root[64], p[128], buf[64];
    char *argv[] = {"/bin/sh", "-c", "echo spawned; echo err 1>&2; exit 3", 0};
    char *bad_argv[] = {"/nonexistent/x", 0};
    posix_spawn_file_actions_t fa;
    pid_t pid;
    int st, fd, r;
    ssize_t n;
    strcpy(root, "/tmp/ftwspawnXXXXXX");
    if (!mkdtemp(root)) return 1;
    rootlen = strlen(root);
    snprintf(p, sizeof p, "%s/a", root); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/a/b", root); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/a/b/f1", root); close(open(p, O_CREAT | O_WRONLY, 0644));
    snprintf(p, sizeof p, "%s/a/f2", root); close(open(p, O_CREAT | O_WRONLY, 0644));
    snprintf(p, sizeof p, "%s/f3", root); close(open(p, O_CREAT | O_WRONLY, 0644));
    snprintf(p, sizeof p, "%s/l", root); symlink("a", p);
    nftw(root, cb, 8, FTW_PHYS);
    printf("pre: files %d dirs %d post %d links %d deepest %d bad %d\n", nf, nd, ndp, nsl, maxlev, bad);
    nf = nd = ndp = nsl = maxlev = 0;
    nftw(root, cb, 8, FTW_PHYS | FTW_DEPTH);
    printf("post: files %d dirs %d post %d links %d deepest %d bad %d\n", nf, nd, ndp, nsl, maxlev, bad);
    printf("stopped: %d\n", nftw(root, stop, 8, FTW_PHYS));

    snprintf(p, sizeof p, "%s/out", root);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    r = posix_spawn(&pid, argv[0], &fa, 0, argv, 0);
    posix_spawn_file_actions_destroy(&fa);
    waitpid(pid, &st, 0);
    fd = open(p, O_RDONLY); n = read(fd, buf, sizeof buf - 1); close(fd);
    buf[n > 0 ? n : 0] = 0;
    printf("spawn %d, exit %d, out \"%s\"\n", r, WIFEXITED(st) ? WEXITSTATUS(st) : -1, strtok(buf, "\n"));
    r = posix_spawn(&pid, bad_argv[0], 0, 0, bad_argv, 0);
    printf("spawn of nothing: %s\n", r == ENOENT ? "ENOENT" : "other");

    r = nftw(root, rm, 8, FTW_PHYS | FTW_DEPTH);
    printf("removed: %d, root left: %d\n", r, access(root, F_OK) == 0);
    return 0;
}
