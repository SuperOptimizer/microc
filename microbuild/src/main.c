/* microbuild: the command line.
     microbuild [build] [TARGET...]     build (default: the root package's `default` target, else all of its targets)
     microbuild test [TARGET...]        build and run tests (default: every test of the root package)
     microbuild query [TARGET...]       list targets; --outputs, --actions
     microbuild gc                      trim the cache to MICROBUILD_CACHE_MAX (default 20G; also hourly, automatically)
     microbuild lock hash [FILE]        deps.lock's hash (mkdeps.sh --hash's normalisation)
     microbuild version
   Options: -j N (MICROBUILD_JOBS; default the CPUs), -k (keep going), -v (print each command), -n (print what would run,
   as make -n; changes nothing), -s (quiet: only failures and the actions' own output), --nice N
   (MICROBUILD_NICE), --platform P, -C DIR. The cache: $MICROBUILD_CACHE, default ~/.cache/microbuild. */
#include "mb.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MB_VERSION "0.1"

static char *find_root(void) {
    const char *e = getenv("MICROBUILD_ROOT");
    char cwd[PATH_MAX];
    if (e) return realpath(e, NULL);
    if (!getcwd(cwd, sizeof cwd)) die("getcwd");
    /* the top of the git checkout holding cwd; else cwd */
    char *d = xstrdup(cwd);
    for (;;) {
        char *g = path_join(d, ".git");
        int there = access(g, F_OK) == 0;
        free(g);
        if (there) return d;
        if (!strcmp(d, "/")) break;
        char *p = path_dir(d);
        free(d);
        d = p;
    }
    free(d);
    return xstrdup(cwd);
}
static char *host_platform(void) {
#if defined(__x86_64__)
    const char *arch = "x64";
#elif defined(__aarch64__)
    const char *arch = "arm64";
#else
    const char *arch = "unknown";
#endif
#if defined(__APPLE__)
    return fmt("darwin-%s", arch);
#else
    return fmt("linux-%s", arch);
#endif
}

static int is_label_arg(const char *s) { return s[0] == ':' || (s[0] == '/' && s[1] == '/'); }

static void usage(void) {
    fputs("usage: microbuild [build|test|query|version] [-j N] [-k] [-v] [-n] [-s] [--nice N] [--platform P] [-C DIR] [TARGET...]\n", stderr);
    exit(2);
}

/* deps.lock's hash: sha256 of it normalised as mkdeps.sh --hash does: '#' to the end of a line dropped, tabs to
   spaces, runs of spaces to one, trimmed, empty lines dropped, each line ended by one newline */
int lock_hash(const char *f, char hx[65]) {
    Buf in = {0}, out = {0};
    if (readfile(f, &in)) return -1;
    for (char *l = in.p; l && *l;) {
        char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char *h = memchr(l, '#', n);
        if (h) n = (size_t)(h - l);
        Buf t = {0};
        int sp = 0;
        for (size_t i = 0; i < n; i++) {
            char c = l[i] == '\t' ? ' ' : l[i];
            if (c == ' ') {
                sp = 1;
                continue;
            }
            if (sp && t.n) bputc(&t, ' ');
            sp = 0;
            bputc(&t, c);
        }
        if (t.n) {
            bput(&out, t.p, t.n);
            bputc(&out, '\n');
        }
        free(t.p);
        l = e ? e + 1 : NULL;
    }
    dig_hex(sha_buf(out.p ? out.p : "", out.n), hx);
    free(in.p);
    free(out.p);
    return 0;
}

char *mb_self; /* this program: the tool of the actions it runs itself (oci) */
static char *self_path(const char *argv0) {
    char b[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
    if (n > 0) return xstrndup(b, (size_t)n);
    if (strchr(argv0, '/') && realpath(argv0, b)) return xstrdup(b);
    return xstrdup(argv0); /* (found on PATH: the tool's identity looks it up there) */
}
int main(int argc, char **argv) {
    mb_self = self_path(argv[0]);
    if (argc > 1 && !strcmp(argv[1], "oci")) return oci_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "exec-spec")) return exec_spec_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "install-files")) return install_main(argc - 2, argv + 2);
    Opts o = {0};
    o.jobs = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (getenv("MICROBUILD_JOBS")) o.jobs = atoi(getenv("MICROBUILD_JOBS"));
    if (getenv("MICROBUILD_NICE")) o.nice = atoi(getenv("MICROBUILD_NICE"));
    const char *cmd = "build", *platform = NULL;
    int qouts = 0, qacts = 0;
    Strs targets = {0};
    int i = 1;
    if (argc > 1 && (!strcmp(argv[1], "build") || !strcmp(argv[1], "test") || !strcmp(argv[1], "query") || !strcmp(argv[1], "version") ||
                     !strcmp(argv[1], "gc") || !strcmp(argv[1], "lock")))
        cmd = argv[i++];
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-j") && i + 1 < argc) o.jobs = atoi(argv[++i]);
        else if (starts_with(a, "-j") && a[2]) o.jobs = atoi(a + 2);
        else if (!strcmp(a, "-k")) o.keep_going = 1;
        else if (!strcmp(a, "-v")) o.verbose = 1;
        else if (!strcmp(a, "-n")) o.dry = 1;
        else if (!strcmp(a, "-s")) o.quiet = 1;
        else if (!strcmp(a, "--nice") && i + 1 < argc) o.nice = atoi(argv[++i]);
        else if (!strcmp(a, "--platform") && i + 1 < argc) platform = argv[++i];
        else if (!strcmp(a, "-C") && i + 1 < argc) {
            if (chdir(argv[++i])) die("cannot enter %s", argv[i]);
        } else if (!strcmp(a, "--outputs")) qouts = 1;
        else if (!strcmp(a, "--actions")) qacts = 1;
        else if (a[0] == '-') usage();
        else spush(&targets, a);
    }
    if (o.jobs < 1) o.jobs = 1;
    if (!strcmp(cmd, "version")) {
        printf("microbuild %s\n", MB_VERSION);
        return 0;
    }
    /* the cache's limit: MICROBUILD_CACHE_MAX bytes (K, M, G suffixes; default 20G) */
    int64_t cmax = 20ll << 30;
    if (getenv("MICROBUILD_CACHE_MAX")) {
        char *e;
        double v = strtod(getenv("MICROBUILD_CACHE_MAX"), &e);
        cmax = (int64_t)(v * (*e == 'G' ? 1 << 30 : *e == 'M' ? 1 << 20 : *e == 'K' ? 1 << 10 : 1));
    }
    if (!strcmp(cmd, "lock")) {
        /* lock hash [FILE]: sha256 of deps.lock normalised as mkdeps.sh --hash does: '#' to the end of a line dropped,
           tabs to spaces, runs of spaces to one, trimmed, empty lines dropped, each line ended by one newline */
        if (!targets.n || strcmp(targets.v[0], "hash")) die("usage: microbuild lock hash [FILE]");
        const char *f = targets.n > 1 ? targets.v[1] : "deps.lock";
        char hx[65];
        if (lock_hash(f, hx)) die("cannot read %s", f);
        printf("%s\n", hx);
        return 0;
    }
    if (!strcmp(cmd, "gc")) {
        const char *cd = getenv("MICROBUILD_CACHE");
        char *cdir = cd ? xstrdup(cd) : fmt("%s/.cache/microbuild", getenv("HOME") ? getenv("HOME") : "/tmp");
        store_open(cdir);
        cache_gc(cmax, 1);
        store_close();
        return 0;
    }
    double t0 = now_s();
    Ws w = {0};
    w.root = find_root();
    if (chdir(w.root)) die("cannot enter %s", w.root);
    w.outdir = xstrdup("build");
    w.host = host_platform();
    w.platform = xstrdup(platform ? platform : w.host);
    const char *cd = getenv("MICROBUILD_CACHE");
    char *cdir = cd ? xstrdup(cd) : fmt("%s/.cache/microbuild", getenv("HOME") ? getenv("HOME") : "/tmp");
    store_open(cdir);
    ws_load_pkg(&w, "");

    /* the targets */
    Strs labels = {0};
    int is_test = !strcmp(cmd, "test");
    if (!targets.n) {
        Target *d = is_test ? NULL : ws_find(&w, ":default", "");
        if (d) spush(&labels, ":default");
        else
            for (int k = 0; k < w.nt; k++)
                if (!*w.t[k]->pkg && (is_test ? !strcmp(w.t[k]->rule, "test") : strcmp(w.t[k]->rule, "test")))
                    spush_own(&labels, fmt(":%s", w.t[k]->name));
    } else
        for (int k = 0; k < targets.n; k++) {
            if (!strcmp(targets.v[k], "//...") || !strcmp(targets.v[k], "...")) {
                for (int j = 0; j < w.nt; j++)
                    if (!is_test || !strcmp(w.t[j]->rule, "test")) spush_own(&labels, fmt("//%s:%s", w.t[j]->pkg, w.t[j]->name));
            } else spush(&labels, targets.v[k]);
        }

    Graph g = {0};
    /* an output path as a target (build/libnwc.a): every root target analysed, then only what that file needs */
    Strs files = {0};
    for (int k = 0; k < labels.n; k++)
        if (!is_label_arg(labels.v[k]) && !ws_find(&w, labels.v[k], "")) spush(&files, labels.v[k]);
    if (files.n) {
        for (int j = 0; j < w.nt; j++)
            if (!*w.t[j]->pkg && strcmp(w.t[j]->rule, "test")) graph_add_target(&w, &g, w.t[j]);
        char *keep = calloc((size_t)g.n, 1);
        Strs want = {0};
        for (int k = 0; k < files.n; k++) {
            char *n = path_norm(files.v[k]);
            spush_own(&want, n);
        }
        for (int changed = 1; changed;) {
            changed = 0;
            for (int i = 0; i < g.n; i++) {
                if (keep[i]) continue;
                for (int o2 = 0; o2 < g.a[i]->outputs.n && !keep[i]; o2++)
                    if (sfind(&want, g.a[i]->outputs.v[o2]) >= 0) {
                        keep[i] = 1;
                        changed = 1;
                        for (int q = 0; q < g.a[i]->inputs.n; q++) spush(&want, g.a[i]->inputs.v[q]);
                    }
            }
        }
        for (int k = 0; k < files.n; k++) {
            int found = 0;
            char *n = path_norm(files.v[k]);
            for (int i = 0; i < g.n; i++)
                if (keep[i] && sfind(&g.a[i]->outputs, n) >= 0) found = 1;
            if (!found) die("no target or output %s", files.v[k]);
            free(n);
        }
        int m = 0;
        for (int i = 0; i < g.n; i++)
            if (keep[i]) {
                g.a[m] = g.a[i];
                g.a[m]->id = m;
                m++;
            }
        g.n = m;
        free(keep);
    }
    for (int k = 0; k < labels.n; k++) {
        if (sfind(&files, labels.v[k]) >= 0) continue;
        Target *t = ws_find(&w, labels.v[k], "");
        if (!t) die("no target %s", labels.v[k]);
        if (!strcmp(cmd, "query") && !qouts && !qacts) {
            printf("//%s:%s %s\n", t->pkg, t->name, t->rule);
            continue;
        }
        graph_add_target(&w, &g, t);
        if (qouts)
            for (int j = 0; j < t->outs.n; j++) printf("%s\n", t->outs.v[j]);
    }
    if (!strcmp(cmd, "query")) {
        if (qacts)
            for (int k = 0; k < g.n; k++) {
                printf("%s:", g.a[k]->desc);
                for (int j = 0; j < g.a[k]->argv.n; j++) printf(" %s", g.a[k]->argv.v[j]);
                printf("\n");
            }
        return 0;
    }
    if (getenv("MICROBUILD_TIMES")) fprintf(stderr, "microbuild: load + analysis %.3f s\n", now_s() - t0);
    int r = run_graph(&w, &g, &o);
    if (!o.dry) cache_autogc(cmax);
    store_close();
    if (getenv("MICROBUILD_TIMES")) fprintf(stderr, "microbuild: total %.3f s\n", now_s() - t0);
    return r;
}
