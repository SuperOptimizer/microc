/* Programs started from a Windows program: every argument arrives as it was given, descriptors, environment, directory. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static char *args[] = {"-child", "", "a b", "\"q\"", "back\\", "sp ace\\", "\\\\\"x", "tab\there", "new\nline", "*?.c", "%PATH%", "^&|<>", ".\\{3\\}", ".\\d+", "..\\1", "C:\\x", "\xc3\xa4\xe2\x82\xac", "'", 0};
enum { NA = sizeof args / sizeof *args - 1 };
static int child(int c, char **v)
{
    char b[64] = "";
    int bad = c != NA + 1;
    for (int i = 1; i < c && !bad; i++) if (strcmp(v[i], args[i - 1])) bad = 1, fprintf(stderr, "argument %d: <%s>\n", i, v[i]);
    fgets(b, sizeof b, stdin);
    printf("child: arguments %s, input %s, env %s, 9 %s\n", bad ? "WRONG" : "ok", b, getenv("GIVEN"), fcntl(9, F_GETFD) < 0 ? "closed" : "open");
    fflush(stdout);
    return bad ? 1 : 33;
}
int main(int c, char **v)
{
    if (c > 1 && !strcmp(v[1], "-child")) return child(c, v);
    if (c > 1 && !strcmp(v[1], "-long")) { /* (they are the program's own to write to, and a forked child's) */
        v[0][0] = v[2][0] = 'Z';
        if (!fork()) { printf("%d arguments of %zu, now %.2s\n", c - 2, strlen(v[2]), v[2]); fflush(stdout); _exit(0); }
        wait(0);
        return 0;
    }
    if (c > 1 && !strcmp(v[1], "-exec")) { char *a[] = {v[0], "-long", "xyz", 0}; execv("/proc/self/exe", a); return 1; }
    setvbuf(stdout, 0, _IOLBF, 0);
    char *av[NA + 2] = {v[0]}, *env[] = {"GIVEN=a value", 0}, b[256];
    for (int i = 0; i < NA; i++) av[i + 1] = args[i];
    int in[2], out[2], st;
    pipe2(in, O_CLOEXEC); pipe2(out, O_CLOEXEC);
    write(in[1], "typed", 5);
    dup3(out[0], 9, O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    pid_t p;
    printf("spawn %d\n", posix_spawn(&p, "/proc/self/exe", &fa, 0, av, env));
    close(in[1]); close(out[1]);
    FILE *f = fdopen(out[0], "r");
    while (fgets(b, sizeof b, f)) fputs(b, stdout);
    waitpid(p, &st, 0);
    printf("status %d\n", WEXITSTATUS(st));
    char **l = calloc(20003, sizeof *l), *x = malloc(100);
    memset(x, 'y', 99); x[99] = 0;
    l[0] = v[0]; l[1] = "-long";
    for (int i = 0; i < 20000; i++) l[i + 2] = x;
    printf("long %d\n", posix_spawn(&p, "/proc/self/exe", 0, 0, l, environ));
    waitpid(p, &st, 0);
    char *e[] = {v[0], "-exec", 0};
    posix_spawn(&p, "/proc/self/exe", 0, 0, e, environ);
    waitpid(p, &st, 0);
    printf("exec'd status %d\n", WEXITSTATUS(st));
    printf("nothing there: %d\n", posix_spawn(&p, "/no/such/program", 0, 0, e, environ) == ENOENT);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "to.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char *s[] = {"sh", "-c", "echo to a file; exit 4", 0};
    posix_spawnp(&p, "sh", &fa, 0, s, environ);
    waitpid(p, &st, 0);
    f = fopen("to.txt", "r"); fgets(b, sizeof b, f); fclose(f);
    printf("redirected %d %s", WEXITSTATUS(st), b);
    printf("system %d\n", WEXITSTATUS(system("test \"$(echo a b | tr a-z A-Z)\" = 'A B' && exit 6")));
    f = popen("sort -r > sorted.txt", "w"); fputs("1\n3\n2\n", f); printf("pclose %d\n", pclose(f));
    f = popen("tr '\\n' ' ' < sorted.txt", "r"); fgets(b, sizeof b, f); pclose(f); printf("sorted %s\n", b);
    /* a batch file: what cmd.exe would read as its own arrives as it is, or is refused */
    f = fopen("args.bat", "w"); fputs("@echo off\r\necho 1%1\r\necho 2%2\r\necho 3%3\r\nexit 5\r\n", f); fclose(f);
    char *t[] = {"args.bat", "a&echo:INJECTED", "x|y<z>^&", "plain", 0};
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "bat.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    printf("batch %d", posix_spawn(&p, "./args.bat", &fa, 0, t, environ));
    waitpid(p, &st, 0);
    printf(" %d", WEXITSTATUS(st));
    f = fopen("bat.txt", "r"); while (fgets(b, sizeof b, f)) b[strcspn(b, "\r\n")] = 0, printf(" <%s>", b); fclose(f);
    static char *const no[] = {"a\"b", "%PATH%", "a\nb"};
    for (int i = 0; i < 3; i++) { t[1] = no[i]; printf(" %d", posix_spawn(&p, "./args.bat", &fa, 0, t, environ) == EINVAL); }
    puts("");
    printf("nothing left: %d\n", waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);
    return 0;
}
