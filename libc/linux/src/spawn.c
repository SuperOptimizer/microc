/* posix_spawn / posix_spawnp (spawn.h): fork, then the file actions in the order they were added, then execve (execvpe for the
   p form). An exec that fails is reported through a close-on-exec pipe, so posix_spawn returns its errno and no child is left. */
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct posix_spawn_act { int what, fd, newfd, oflag; mode_t mode; char *path; };
enum { A_OPEN, A_CLOSE, A_DUP2 };

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa) { fa->n = fa->cap = 0; fa->act = 0; return 0; }
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa)
{
    int k;
    for (k = 0; k < fa->n; k++)
        free(fa->act[k].path);
    free(fa->act);
    fa->n = fa->cap = 0, fa->act = 0;
    return 0;
}
static struct posix_spawn_act *add(posix_spawn_file_actions_t *fa)
{
    if (fa->n == fa->cap) {
        int c = fa->cap ? 2 * fa->cap : 4;
        struct posix_spawn_act *a = (struct posix_spawn_act *)realloc(fa->act, (size_t)c * sizeof *a);
        if (!a)
            return 0;
        fa->act = a, fa->cap = c;
    }
    memset(&fa->act[fa->n], 0, sizeof fa->act[0]);
    return &fa->act[fa->n++];
}
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd, const char *path, int oflag, mode_t mode)
{
    struct posix_spawn_act *a;
    char *p;
    if (fd < 0)
        return EBADF;
    if (!(p = strdup(path)) || !(a = add(fa))) {
        free(p);
        return ENOMEM;
    }
    a->what = A_OPEN, a->fd = fd, a->path = p, a->oflag = oflag, a->mode = mode;
    return 0;
}
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd)
{
    struct posix_spawn_act *a;
    if (fd < 0)
        return EBADF;
    if (!(a = add(fa)))
        return ENOMEM;
    a->what = A_CLOSE, a->fd = fd;
    return 0;
}
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd)
{
    struct posix_spawn_act *a;
    if (fd < 0 || newfd < 0)
        return EBADF;
    if (!(a = add(fa)))
        return ENOMEM;
    a->what = A_DUP2, a->fd = fd, a->newfd = newfd;
    return 0;
}
int posix_spawnattr_init(posix_spawnattr_t *a) { a->flags = 0; return 0; }
int posix_spawnattr_destroy(posix_spawnattr_t *a) { (void)a; return 0; }
int posix_spawnattr_setflags(posix_spawnattr_t *a, short flags) { a->flags = flags; return 0; }
int posix_spawnattr_getflags(const posix_spawnattr_t *a, short *flags) { *flags = (short)a->flags; return 0; }


/* in the child: an errno, if the program did not start */
static int run(const char *path, const posix_spawn_file_actions_t *fa, char *const argv[], char *const envp[], int p)
{
    int k;
    for (k = 0; fa && k < fa->n; k++) {
        const struct posix_spawn_act *a = &fa->act[k];
        int fd;
        if (a->what == A_CLOSE)
            close(a->fd);
        else if (a->what == A_DUP2) {
            if (dup2(a->fd, a->newfd) < 0)
                return errno;
        } else {
            if ((fd = open(a->path, a->oflag, a->mode)) < 0)
                return errno;
            if (fd != a->fd) {
                if (dup2(fd, a->fd) < 0)
                    return errno;
                close(fd);
            }
        }
    }
    if (p)
        execvpe(path, argv, envp ? envp : environ);
    else
        execve(path, argv, envp ? envp : environ);
    return errno;
}

#ifdef __mcc_windows__
/* Windows has no fork: the library's copies the memory (linux/windows/winproc.c), which a program's start need not
   wait for. This child is the caller itself with descriptors of its own, until the program starts. */
struct job { const char *path; const posix_spawn_file_actions_t *fa; char *const *argv, *const *envp; int p, e; };
static int child(void *arg)
{
    struct job *j = (struct job *)arg;
    j->e = run(j->path, j->fa, j->argv, j->envp, j->p);
    return 127;
}
long __clone_raw(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *fs, int *ctid);
static int spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, char *const argv[], char *const envp[], int p)
{
    struct job j = {path, fa, argv, envp, p, 0};
    int was = errno;
    long c = __clone_raw(child, 0, 0x4100 | 17 /* CLONE_VM | CLONE_VFORK | SIGCHLD */, &j, 0, 0, 0);
    errno = was;
    if (c < 0)
        return (int)-c;
    if (j.e) {
        waitpid((pid_t)c, 0, 0);
        errno = was;
        return j.e;
    }
    if (pid)
        *pid = (pid_t)c;
    return 0;
}
#else
static int spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, char *const argv[], char *const envp[], int p)
{
    int pf[2], e = 0;
    pid_t c;
    ssize_t n;
    if (pipe(pf) != 0)
        return errno;
    fcntl(pf[1], F_SETFD, FD_CLOEXEC);
    c = fork();
    if (c < 0) {
        e = errno;
        close(pf[0]), close(pf[1]);
        return e;
    }
    if (c == 0) {
        close(pf[0]);
        e = run(path, fa, argv, envp, p);
        n = write(pf[1], &e, sizeof e);
        (void)n;
        _exit(127);
    }
    close(pf[1]);
    n = read(pf[0], &e, sizeof e);
    close(pf[0]);
    if (n == (ssize_t)sizeof e) {
        waitpid(c, 0, 0);
        return e;
    }
    if (pid)
        *pid = c;
    return 0;
}
#endif

int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr,
                char *const argv[], char *const envp[])
{
    (void)attr;
    return spawn(pid, path, fa, argv, envp, 0);
}

int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr,
                 char *const argv[], char *const envp[])
{
    (void)attr;
    return spawn(pid, file, fa, argv, envp, 1);
}
