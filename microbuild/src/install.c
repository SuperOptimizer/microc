/* microbuild install-files LIST DEST STRIP PATH...: the install rule's action. Each PATH (a file, a link, or a directory:
   all of it) to DEST/<PATH without the STRIP prefix>, modes and links kept; a file already there with the same
   contents is left alone (a second install is quick). LIST: what it installed, one path in DEST a line. */
#include "mb.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int same_file(const char *a, const char *b) {
    struct stat sa, sb;
    if (stat(a, &sa) || stat(b, &sb) || sa.st_size != sb.st_size || (sa.st_mode & 07777) != (sb.st_mode & 07777)) return 0;
    Buf x = {0}, y = {0};
    int r = readfile(a, &x) == 0 && readfile(b, &y) == 0 && x.n == y.n && !memcmp(x.p, y.p, x.n);
    free(x.p);
    free(y.p);
    return r;
}

static int put(const char *src, const char *dst, Buf *list) {
    struct stat st;
    if (lstat(src, &st)) {
        fprintf(stderr, "microbuild install: no %s\n", src);
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdirs(dst)) return -1;
        DIR *d = opendir(src);
        if (!d) return -1;
        Strs names = {0};
        struct dirent *e;
        while ((e = readdir(d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) spush(&names, e->d_name);
        closedir(d);
        int r = 0;
        for (int i = 0; i < names.n; i++) {
            char *s = path_join(src, names.v[i]), *t = path_join(dst, names.v[i]);
            r |= put(s, t, list);
            free(s);
            free(t);
            free(names.v[i]);
        }
        free(names.v);
        return r;
    }
    if (mkdirs_for(dst)) return -1;
    bprintf(list, "%s\n", dst);
    if (S_ISLNK(st.st_mode)) {
        char l[4096], m[4096];
        ssize_t n = readlink(src, l, sizeof l - 1), k = readlink(dst, m, sizeof m - 1);
        if (n < 0) return -1;
        l[n] = 0;
        if (k == n && !memcmp(l, m, (size_t)n)) return 0;
        unlink(dst);
        return symlink(l, dst);
    }
    if (same_file(src, dst)) return 0;
    Buf b = {0};
    if (readfile(src, &b)) return -1;
    unlink(dst); /* (a running program keeps the old one) */
    int r = writefile_atomic(dst, b.p ? b.p : "", b.n, (int)(st.st_mode & 07777));
    free(b.p);
    return r;
}

int install_main(int argc, char **argv) {
    if (argc < 3) {
        fputs("usage: microbuild install-files LIST DEST STRIP PATH...\n", stderr);
        return 2;
    }
    const char *dest = argv[1], *strip = argv[2];
    size_t sl = strlen(strip);
    Buf list = {0};
    int r = 0;
    for (int i = 3; i < argc; i++) {
        const char *p = argv[i], *rel = p;
        if (sl && !strncmp(p, strip, sl) && (p[sl] == '/' || !p[sl])) rel = p[sl] ? p + sl + 1 : "";
        char *dst = *rel ? path_join(dest, rel) : xstrdup(dest);
        if (put(p, dst, &list)) {
            fprintf(stderr, "microbuild install: cannot install %s as %s: %s\n", p, dst, strerror(errno));
            r = 1;
        }
        free(dst);
    }
    if (!r && writefile_atomic(argv[0], list.p ? list.p : "", list.n, 0644)) r = 1;
    free(list.p);
    return r;
}
