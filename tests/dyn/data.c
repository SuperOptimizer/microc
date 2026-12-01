/* The C library's own data used from a program: environ, the streams, errno, getopt's variables, the program's
   name. In a dynamically linked program that is not position-independent these are copies the program holds, and
   the library must mean the same objects. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
extern char **environ;
static FILE **streams[3] = {&stdin, &stdout, &stderr};
int main(int argc, char **argv)
{
    static char *fake[] = {"prog", "-a", "-b", "value", "rest", 0};
    static char *env2[] = {"ONLY=this", 0};
    int c, n = 0;
    char **e;
    (void)argc;
    setenv("DYN_TEST_VAR", "set", 1);
    for (e = environ; *e; e++)
        n += strncmp(*e, "DYN_TEST_VAR=", 13) == 0;
    printf("environ sees setenv: %d getenv %s\n", n, getenv("DYN_TEST_VAR"));
    environ = env2;
    printf("getenv after environ = ...: %s %s\n", getenv("ONLY"), getenv("DYN_TEST_VAR") ? "still" : "gone");
    while ((c = getopt(5, fake, "ab:")) != -1)
        printf("option %c arg %s optind %d\n", c, optarg ? optarg : "-", optind);
    printf("rest %s\n", fake[optind]);
    fprintf(stdout, "stdout is stream %d\n", *streams[1] == stdout);
    fprintf(*streams[2], "to stderr\n");
    errno = 0;
    if (!fopen("/nonexistent/file", "r"))
        printf("errno %s\n", errno == ENOENT ? "ENOENT" : "other");
    errno = 0;
    strtol("99999999999999999999", 0, 10);
    printf("errno %s\n", errno == ERANGE ? "ERANGE" : "other");
    printf("name %s\n", strcmp(program_invocation_short_name, strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0]) == 0 ? "ok" : "differs");
    return 0;
}
