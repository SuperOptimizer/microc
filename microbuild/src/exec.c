/* The executor: keys, cache lookups, running actions -j at a time, storing results.
   An action's key: SHA-256 over the format, the toolchain's identity, the host CPU (when -march=native), the cwd (when
   -g puts it into the output), argv, env, and its inputs' (path, digest), sorted; then, for a compile, the headers it
   read last time (a manifest per pre-key, as ccache does). */
#include "mb.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <unistd.h>

/* ---- identities ---- */
static Strs tool_names;
static Dig *tool_digs;
static Strs tool_roots; /* directories whose headers the toolchain identity covers */

static char *which(const char *t) {
    if (strchr(t, '/')) return xstrdup(t);
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    char *p = xstrdup(path);
    for (char *s = strtok(p, ":"); s; s = strtok(NULL, ":")) {
        char *c = path_join(s, t);
        if (access(c, X_OK) == 0) {
            free(p);
            return c;
        }
        free(c);
    }
    free(p);
    return xstrdup(t);
}
static int scmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void tree_hash(Sha *s, const char *root, const char *rel) {
    char *d = path_join(root, rel);
    DIR *dp = opendir(d);
    if (!dp) {
        free(d);
        return;
    }
    Strs names = {0};
    struct dirent *e;
    while ((e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) spush(&names, e->d_name);
    closedir(dp);
    qsort(names.v, (size_t)names.n, sizeof *names.v, scmp);
    for (int i = 0; i < names.n; i++) {
        char *r = path_join(rel, names.v[i]);
        char *a = path_join(root, r);
        struct stat st;
        if (lstat(a, &st) == 0) {
            sha_str(s, r);
            if (S_ISDIR(st.st_mode)) {
                sha_str(s, "d");
                tree_hash(s, root, r);
            } else if (S_ISLNK(st.st_mode)) {
                char l[PATH_MAX];
                ssize_t n = readlink(a, l, sizeof l - 1);
                l[n < 0 ? 0 : n] = 0;
                sha_str(s, "l");
                sha_str(s, l);
            } else {
                Dig fd;
                int mode = 0;
                if (file_digest(a, &fd, &mode) == 0) {
                    sha_str(s, mode & 0111 ? "x" : "f");
                    sha_update(s, fd.b, 32);
                }
            }
        }
        free(a);
        free(r);
        free(names.v[i]);
    }
    free(names.v);
    free(d);
}
static void run_capture(const char *cmd, Sha *s) {
    FILE *f = popen(cmd, "r");
    if (!f) return;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha_update(s, buf, n);
    pclose(f);
}
/* a toolchain: an install directory (one with VERSION beside the compiler) is identified by its whole tree; a host compiler
   (cc) by its binary, the programs it runs (cc1, as, ld) and --version */
Dig tool_identity(const char *tool) {
    int i = sfind(&tool_names, tool);
    if (i >= 0) return tool_digs[i];
    char *w = which(tool);
    char rp[PATH_MAX];
    if (!realpath(w, rp)) die("the tool %s is not there", tool);
    Sha s;
    sha_init(&s);
    sha_str(&s, "tool");
    char *dir = path_dir(rp), *ver = path_join(dir, "VERSION");
    if (access(ver, F_OK) == 0) {
        sha_str(&s, "tree");
        tree_hash(&s, dir, "");
        spush(&tool_roots, dir);
        char *wd = path_dir(w);
        if (*wd && strcmp(wd, dir)) {
            char *r = path_norm(wd);
            spush_own(&tool_roots, fmt("%s/", r));
            free(r);
        }
        free(wd);
        char *d2 = fmt("%s/", dir);
        spush_own(&tool_roots, d2);
    } else {
        Dig d;
        file_digest(rp, &d, NULL);
        sha_update(&s, d.b, 32);
        const char *b = strrchr(rp, '/') + 1;
        if (!strcmp(b, "cc") || !strcmp(b, "c89") || !strcmp(b, "c99") || starts_with(b, "gcc") || strstr(b, "-gcc") || starts_with(b, "clang")) {
            /* cached by the binary's digest: these run the compiler */
            char h[65];
            dig_hex(d, h);
            Dig key = sha_buf(h, 64);
            Buf rec = {0};
            if (ac_get("t", key, &rec) == 0 && rec.n == 32) sha_update(&s, rec.p, 32);
            else {
                Sha t;
                sha_init(&t);
                const char *progs[] = {"cc1", "as", "ld", "collect2", NULL};
                for (int k = 0; progs[k]; k++) {
                    char *c = fmt("'%s' -print-prog-name=%s 2>/dev/null", rp, progs[k]);
                    FILE *f = popen(c, "r");
                    char line[PATH_MAX] = {0};
                    if (f) {
                        if (fgets(line, sizeof line, f)) line[strcspn(line, "\n")] = 0;
                        pclose(f);
                    }
                    char *pw = which(line);
                    Dig pd;
                    if (*line && file_digest(pw, &pd, NULL) == 0) sha_update(&t, pd.b, 32);
                    free(pw);
                    free(c);
                }
                char *c = fmt("'%s' --version 2>&1", rp);
                run_capture(c, &t);
                free(c);
                Dig td = sha_final(&t);
                ac_put("t", key, td.b, 32);
                sha_update(&s, td.b, 32);
            }
            free(rec.p);
        }
    }
    free(ver);
    free(dir);
    free(w);
    Dig r = sha_final(&s);
    spush(&tool_names, tool);
    tool_digs = xrealloc(tool_digs, (size_t)tool_names.n * sizeof *tool_digs);
    tool_digs[tool_names.n - 1] = r;
    return r;
}
static int under_tool(const char *p) {
    for (int i = 0; i < tool_roots.n; i++)
        if (ends_with(tool_roots.v[i], "/") && starts_with(p, tool_roots.v[i])) return 1;
    return 0;
}
Dig host_cpu_id(void) {
    static int done;
    static Dig d;
    if (done) return d;
    done = 1;
    Buf b = {0};
    Sha s;
    sha_init(&s);
    sha_str(&s, "cpu");
    if (readfile("/proc/cpuinfo", &b) == 0) {
        /* the first CPU's model and flags */
        const char *keys[] = {"vendor_id", "model name", "flags", "Features", "CPU implementer", "CPU part", NULL};
        for (int k = 0; keys[k]; k++) {
            const char *l = strstr(b.p, keys[k]);
            if (!l) continue;
            const char *e = strchr(l, '\n');
            sha_update(&s, l, e ? (size_t)(e - l) : strlen(l));
        }
    }
    free(b.p);
    d = sha_final(&s);
    return d;
}

/* ---- keys ---- */
static const char *ROOT;
/* -g writes the compile directory into the output, unless a prefix map rewrites the workspace root away */
static int needs_cwd(Action *a) {
    int g = 0;
    for (int i = 0; i < a->argv.n; i++) {
        const char *x = a->argv.v[i];
        if (starts_with(x, "-g") && strcmp(x, "-g0")) g = 1;
        const char *m = starts_with(x, "-ffile-prefix-map=") ? x + 18 : starts_with(x, "-fdebug-prefix-map=") ? x + 19 : NULL;
        size_t rl = strlen(ROOT);
        if (m && !strncmp(m, ROOT, rl) && m[rl] == '=') return 0;
    }
    return g;
}
static int needs_cpu(Action *a) {
    for (int i = 0; i < a->argv.n; i++)
        if (strstr(a->argv.v[i], "=native")) return 1;
    return 0;
}
static int prekey(Action *a, Dig *out, char **missing) {
    Sha s;
    sha_init(&s);
    sha_str(&s, MB_FORMAT);
    if (a->tool) {
        Dig t = tool_identity(a->tool);
        sha_update(&s, t.b, 32);
    }
    if (needs_cpu(a)) {
        Dig c = host_cpu_id();
        sha_update(&s, c.b, 32);
    }
    if (needs_cwd(a)) sha_str(&s, ROOT);
    sha_str(&s, "argv");
    for (int i = 0; i < a->argv.n; i++) sha_str(&s, a->argv.v[i]);
    sha_str(&s, "env");
    for (int i = 0; i < a->env.n; i++) sha_str(&s, a->env.v[i]);
    sha_str(&s, "out");
    for (int i = 0; i < a->outputs.n; i++) sha_str(&s, a->outputs.v[i]);
    sha_str(&s, "outdirs");
    for (int i = 0; i < a->outdirs.n; i++) sha_str(&s, a->outdirs.v[i]);
    sha_str(&s, "in");
    Strs in = {0};
    for (int i = 0; i < a->inputs.n; i++)
        if (sfind(&in, a->inputs.v[i]) < 0) spush(&in, a->inputs.v[i]);
    qsort(in.v, (size_t)in.n, sizeof *in.v, scmp);
    int r = 0;
    for (int i = 0; i < in.n; i++) {
        Dig d;
        int mode;
        if (file_digest(in.v[i], &d, &mode)) {
            if (sfind(&tree_skip, in.v[i]) >= 0 && errno == ENOENT) { /* an out_dir its action did not make: absent */
                sha_str(&s, in.v[i]);
                sha_str(&s, "absent");
                continue;
            }
            if (missing && !*missing) *missing = xstrdup(in.v[i]);
            r = -1;
            continue;
        }
        sha_str(&s, in.v[i]);
        sha_update(&s, d.b, 32);
        sha_str(&s, mode & 0111 ? "x" : "f");
    }
    for (int i = 0; i < in.n; i++) free(in.v[i]);
    free(in.v);
    *out = sha_final(&s);
    return r;
}
/* the full key from a pre-key and a list of discovered inputs; -1 when one of them is gone */
/* an action's key from its fields and the files as they are here (exec-spec: the worker's check of a spec; root:
   the workspace, for actions whose key holds it) */
int action_key(Action *a, const char *root, Dig *out) {
    ROOT = root;
    return prekey(a, out, NULL);
}
static int fullkey(Dig pre, Strs *deps, Dig *out) {
    Sha s;
    sha_init(&s);
    sha_update(&s, pre.b, 32);
    for (int i = 0; i < deps->n; i++) {
        Dig d;
        if (file_digest(deps->v[i], &d, NULL)) return -1;
        sha_str(&s, deps->v[i]);
        sha_update(&s, d.b, 32);
    }
    *out = sha_final(&s);
    return 0;
}

/* manifest: up to 8 entries, newest first: "e N\n" then N paths */
typedef struct { Strs *e; int n; } Manifest;
static Manifest man_read(Dig pre) {
    Manifest m = {0};
    Buf b = {0};
    if (ac_get("m", pre, &b)) return m;
    char *p = b.p;
    while (p && *p) {
        int n = 0;
        if (sscanf(p, "e %d", &n) != 1) break;
        p = strchr(p, '\n');
        if (!p) break;
        p++;
        m.e = xrealloc(m.e, (size_t)(m.n + 1) * sizeof *m.e);
        Strs *s = &m.e[m.n++];
        memset(s, 0, sizeof *s);
        for (int i = 0; i < n && *p; i++) {
            char *e = strchr(p, '\n');
            if (!e) break;
            spush_own(s, xstrndup(p, (size_t)(e - p)));
            p = e + 1;
        }
    }
    free(b.p);
    return m;
}
static void man_write(Dig pre, Strs *deps, Manifest *old) {
    Buf b = {0};
    bprintf(&b, "e %d\n", deps->n);
    for (int i = 0; i < deps->n; i++) bprintf(&b, "%s\n", deps->v[i]);
    for (int k = 0, kept = 1; k < old->n && kept < 8; k++) {
        Strs *s = &old->e[k];
        int same = s->n == deps->n;
        for (int i = 0; same && i < s->n; i++) same = !strcmp(s->v[i], deps->v[i]);
        if (same) continue;
        bprintf(&b, "e %d\n", s->n);
        for (int i = 0; i < s->n; i++) bprintf(&b, "%s\n", s->v[i]);
        kept++;
    }
    ac_put("m", pre, b.p, b.n);
    free(b.p);
}

/* result: "o HEX MODE PATH" lines */
static int DRY;
/* a record's lines: "o HEX MODE PATH" files; for each out_dir "t DIR", then its "e DIR", "f HEX MODE FILE", "l FILE\tTARGET" */
static int entry_fresh(const char *line) {
    Dig d;
    struct stat st;
    if (line[0] == 'e') return stat(line + 2, &st) == 0 && S_ISDIR(st.st_mode);
    if (line[0] == 'l') {
        const char *tab = strchr(line, '\t');
        if (!tab) return 0;
        char *path = xstrndup(line + 2, (size_t)(tab - line - 2));
        char l[4096];
        ssize_t n = readlink(path, l, sizeof l - 1);
        free(path);
        return n >= 0 && (size_t)n == strlen(tab + 1) && !memcmp(l, tab + 1, (size_t)n);
    }
    const char *path = strchr(line + 67, ' ');
    if (!path || hex_dig(line + 2, &d)) return 0;
    unsigned mode = 0;
    sscanf(line + 67, "%o", &mode);
    if (!file_fresh(path + 1, d)) return 0;
    if (stat(path + 1, &st) == 0 && (st.st_mode & 07777) != mode && !DRY) chmod(path + 1, mode);
    return 1;
}
static int entry_make(const char *line) {
    if (line[0] == 'e') return mkdirs(line + 2);
    if (line[0] == 'l') {
        const char *tab = strchr(line, '\t');
        if (!tab) return -1;
        char *path = xstrndup(line + 2, (size_t)(tab - line - 2));
        mkdirs_for(path);
        unlink(path);
        int r = symlink(tab + 1, path);
        free(path);
        return r;
    }
    Dig d;
    unsigned mode = 0;
    const char *path = strchr(line + 67, ' ');
    if (!path || hex_dig(line + 2, &d) || sscanf(line + 67, "%o", &mode) != 1) return -1;
    mkdirs_for(path + 1);
    return cas_get_file(d, path + 1, (int)mode);
}
static int result_restore(Dig key, Action *a, int *restored) {
    Buf b = {0};
    if (ac_get("a", key, &b)) return -1;
    Strs lines = {0};
    for (char *p = b.p; p && *p;) {
        char *e = strchr(p, '\n');
        if (!e) break;
        spush_own(&lines, xstrndup(p, (size_t)(e - p)));
        p = e + 1;
    }
    free(b.p);
    int ok = 0, n = 0, nt = 0;
    *restored = 0;
    for (int i = 0; i < lines.n && !ok; i++) {
        char *l = lines.v[i];
        if (l[0] == 'o' && l[1] == ' ') {
            Dig d;
            unsigned mode = 0;
            char *sp = strchr(l + 2, ' ');
            char *path = sp ? strchr(sp + 1, ' ') : NULL;
            if (!sp || !path || hex_dig(l + 2, &d) || sscanf(sp + 1, "%o", &mode) != 1 || sfind(&a->outputs, path + 1) < 0) {
                ok = -1;
                break;
            }
            n++;
            cache_touch_blob(d);
            if (entry_fresh(l)) continue;
            if (DRY) {
                if (!cas_has(d)) ok = -1;
                *restored = 1;
                continue;
            }
            if (entry_make(l)) ok = -1;
            *restored = 1;
        } else if (l[0] == 't' && l[1] == ' ') {
            /* a tree: fresh when every entry is; else removed and made again whole */
            if (sfind(&a->outdirs, l + 2) < 0) {
                ok = -1;
                break;
            }
            nt++;
            int j = i + 1, fresh = 1;
            for (; j < lines.n && lines.v[j][0] != 't' && lines.v[j][0] != 'o'; j++) {
                if (lines.v[j][0] == 'f') {
                    Dig d;
                    if (hex_dig(lines.v[j] + 2, &d) == 0) cache_touch_blob(d);
                }
                if (fresh && !entry_fresh(lines.v[j])) fresh = 0;
            }
            struct stat dst;
            if (j == i + 1 && lstat(l + 2, &dst) == 0) fresh = 0; /* recorded absent, now there */
            if (!fresh) {
                *restored = 1;
                if (DRY) {
                    for (int k = i + 1; k < j; k++) {
                        Dig d;
                        if (lines.v[k][0] == 'f' && (hex_dig(lines.v[k] + 2, &d) || !cas_has(d))) ok = -1;
                    }
                } else {
                    rmtree(l + 2);
                    for (int k = i + 1; k < j && !ok; k++)
                        if (entry_make(lines.v[k])) ok = -1;
                }
            }
            i = j - 1;
        }
    }
    for (int i = 0; i < lines.n; i++) free(lines.v[i]);
    free(lines.v);
    if (!ok && (n != a->outputs.n || nt != a->outdirs.n)) ok = -1;
    if (!ok) cache_touch_ac("a", key);
    return ok;
}
static char *logpath(Action *a);
static void trust_outputs(Action *a);
/* the digests the action's process stored (spawn), else stored here */
static int result_store(Dig key, Action *a) {
    Buf b = {0}, res = {0};
    bputs(&b, MB_FORMAT "\n");
    char *rp = fmt("%s.res", a->log ? a->log : logpath(a));
    int have = readfile(rp, &res) == 0;
    unlink(rp);
    free(rp);
    char *line = have ? res.p : NULL;
    for (int i = 0; i < a->outputs.n; i++) {
        Dig d;
        struct stat st;
        unsigned mode = 0;
        if (line && hex_dig(line, &d) == 0 && sscanf(line + 64, " %o", &mode) == 1) {
            line = strchr(line, '\n');
            if (line) line++;
            if (stat(a->outputs.v[i], &st)) {
                free(b.p);
                free(res.p);
                return -1;
            }
        } else if (stat(a->outputs.v[i], &st) || cas_put_file(a->outputs.v[i], &d)) {
            free(b.p);
            free(res.p);
            return -1;
        }
        statcache_put(a->outputs.v[i], d);
        char h[65];
        dig_hex(d, h);
        bprintf(&b, "o %s %o %s\n", h, (unsigned)(st.st_mode & 07777), a->outputs.v[i]);
    }
    free(res.p);
    /* the trees: as the action's process stored them (.tree), else stored here */
    char *tp = fmt("%s.tree", a->log ? a->log : logpath(a));
    Buf tr = {0};
    int have_t = a->outdirs.n && readfile(tp, &tr) == 0;
    unlink(tp);
    free(tp);
    if (have_t) bput(&b, tr.p, tr.n);
    else
        for (int i = 0; i < a->outdirs.n; i++) {
            bprintf(&b, "t %s\n", a->outdirs.v[i]);
            if (tree_store(a->outdirs.v[i], &b)) {
                free(b.p);
                free(tr.p);
                return -1;
            }
        }
    free(tr.p);
    int r = ac_put("a", key, b.p, b.n);
    free(b.p);
    if (!r && a->outdirs.n) {
        Dig k = a->key;
        a->key = key;
        trust_outputs(a);
        a->key = k;
    }
    return r;
}

/* the cache: a hit restores the outputs. 1 hit, 0 miss */
/* the cache, changing nothing: 1 a hit (*restore: some outputs must come from the content store), 0 a miss */
static int lookup(Action *a, int *restore) {
    int saved = DRY, hit = 0, r = 0;
    DRY = 1;
    if (a->depfile) {
        Manifest m = man_read(a->prekey);
        for (int k = 0; k < m.n && !hit; k++) {
            Dig fk;
            if (fullkey(a->prekey, &m.e[k], &fk) == 0 && result_restore(fk, a, &r) == 0) {
                a->key = fk;
                hit = 1;
            }
        }
        for (int k = 0; k < m.n; k++) {
            for (int i = 0; i < m.e[k].n; i++) free(m.e[k].v[i]);
            free(m.e[k].v);
        }
        free(m.e);
    } else {
        a->key = a->prekey;
        hit = result_restore(a->key, a, &r) == 0;
    }
    DRY = saved;
    *restore = hit && r;
    return hit;
}
/* outputs a child restored: their digests into the stat cache, from the action's record */
static void trust_outputs(Action *a) {
    Buf b = {0};
    if (ac_get("a", a->key, &b)) return;
    for (char *p = b.p; p && *p;) {
        char *e = strchr(p, '\n');
        if (!e) break;
        *e = 0;
        Dig d;
        char *path = (p[0] == 'o' || p[0] == 'f') && strlen(p) > 68 ? strchr(p + 67, ' ') : NULL;
        if (path && hex_dig(p + 2, &d) == 0) statcache_put(path + 1, d);
        p = e + 1;
    }
    free(b.p);
}

/* the record's output digests, in output order, as the action's process writes them (spawn): "HEX MODE" lines */
static void res_from_record(Action *a, const char *rp) {
    Buf b = {0}, res = {0};
    if (ac_get("a", a->key, &b)) return;
    for (int i = 0; i < a->outputs.n; i++)
        for (char *p = b.p; p && *p;) {
            char *e = strchr(p, '\n');
            if (!e) break;
            char *path = p[0] == 'o' && e - p > 68 ? memchr(p + 67, ' ', (size_t)(e - p - 67)) : NULL;
            if (path && (size_t)(e - path - 1) == strlen(a->outputs.v[i]) && !strncmp(path + 1, a->outputs.v[i], (size_t)(e - path - 1))) {
                bput(&res, p + 2, (size_t)(path - p - 2));
                bputc(&res, '\n');
                break;
            }
            p = e + 1;
        }
    writefile_atomic(rp, res.p ? res.p : "", res.n, 0644);
    free(b.p);
    free(res.p);
}
/* the record's blobs into the local store: 0 when every output's blob is there */
static int fetch_blobs(Dig key) {
    Buf b = {0};
    if (ac_get("a", key, &b)) return -1;
    int r = 0;
    for (char *p = b.p; p && *p && !r;) {
        char *e = strchr(p, '\n');
        if (!e) break;
        Dig d;
        if ((p[0] == 'o' || p[0] == 'f') && hex_dig(p + 2, &d) == 0 && !cas_has(d)) r = remote_get_blob(d);
        p = e + 1;
    }
    free(b.p);
    return r;
}
/* after a local miss, in the action's own process: the remote's record (through its manifest for a compile) and blobs */
static int remote_lookup(Action *a) {
    Buf rec = {0};
    if (!a->depfile) {
        a->key = a->prekey;
        int r = (ac_get("a", a->key, &rec) == 0 || remote_get_record("a", a->key, &rec) == 0) && fetch_blobs(a->key) == 0;
        free(rec.p);
        return r;
    }
    Manifest local = man_read(a->prekey);
    Buf mb = {0};
    if (remote_get_record("m", a->prekey, &mb)) {
        free(mb.p);
        return 0;
    }
    /* the remote's entries, then the local ones kept */
    Manifest m = man_read(a->prekey);
    for (int k = 0; k < local.n; k++) man_write(a->prekey, &local.e[k], &m), m = man_read(a->prekey);
    int hit = 0;
    for (int k = 0; k < m.n && !hit; k++) {
        Dig fk;
        if (fullkey(a->prekey, &m.e[k], &fk)) continue;
        if ((ac_get("a", fk, &rec) == 0 || remote_get_record("a", fk, &rec) == 0) && fetch_blobs(fk) == 0) {
            a->key = fk;
            hit = 1;
        }
    }
    free(rec.p);
    free(mb.p);
    return hit;
}

static void parse_depfile(Action *a, Strs *deps) {
    Buf b = {0};
    if (readfile(a->depfile, &b)) return;
    /* make syntax: "out: a b \\\n c"; the first token ending in ':' is the target */
    char *p = b.p;
    int seen_colon = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || (*p == '\\' && (p[1] == '\n' || p[1] == '\r'))) p++;
        if (!*p) break;
        Buf t = {0};
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (*p == '\\' && p[1] == ' ') {
                bputc(&t, ' ');
                p += 2;
                continue;
            }
            if (*p == '\\' && (p[1] == '\n' || p[1] == '\r')) break;
            bputc(&t, *p++);
        }
        char *tok = bstr(&t);
        size_t l = strlen(tok);
        if (!seen_colon && l && tok[l - 1] == ':') {
            seen_colon = 1;
            free(tok);
            continue;
        }
        if (!seen_colon || !strcmp(tok, ":")) {
            free(tok);
            continue;
        }
        char *n = path_norm(tok);
        free(tok);
        if (!under_tool(n) && sfind(&a->inputs, n) < 0 && sfind(deps, n) < 0) spush(deps, n);
        free(n);
    }
    free(b.p);
    qsort(deps->v, (size_t)deps->n, sizeof *deps->v, scmp);
}

/* ---- running ---- */
static Strs base_env;
static void child_env(Action *a, Strs *env) {
    for (int i = 0; i < base_env.n; i++) spush(env, base_env.v[i]);
    for (int i = 0; i < a->env.n; i++) spush(env, a->env.v[i]);
    spush_own(env, NULL);
}
static int copy_file(const char *from, const char *to) {
    Buf b = {0};
    struct stat st;
    if (stat(from, &st) || readfile(from, &b)) return -1;
    int r = writefile_atomic(to, b.p, b.n, (int)(st.st_mode & 07777));
    free(b.p);
    return r;
}
static char *logpath(Action *a) { return fmt("%s/.mb/log/%d", getenv("MB_OUTDIR"), a->id); }

/* in the action's process, after a remote hit: its outputs restored and its results written for the parent; exits */
static void child_restore(Action *a) {
    int r;
    DRY = 0;
    if (result_restore(a->key, a, &r) == 0) {
        char *rp = fmt("%s.res", a->log ? a->log : logpath(a));
        res_from_record(a, rp);
        if (a->outdirs.n) {
            Buf rec = {0};
            if (ac_get("a", a->key, &rec) == 0) {
                char *t0 = !strncmp(rec.p, "t ", 2) ? rec.p : strstr(rec.p, "\nt ");
                if (t0 && t0 != rec.p) t0++;
                char *tp = fmt("%s.tree", a->log ? a->log : logpath(a));
                if (t0) writefile_atomic(tp, t0, strlen(t0), 0644);
                free(tp);
            }
            free(rec.p);
        }
        char *mk = fmt("%s.remote", a->log ? a->log : logpath(a));
        writefile_atomic(mk, "", 0, 0644);
        _exit(0);
    }
}
static pid_t spawn(Action *a, Opts *o) {
    for (int i = 0; i < a->outputs.n; i++) {
        unlink(a->outputs.v[i]);
        mkdirs_for(a->outputs.v[i]);
    }
    for (int i = 0; i < a->outdirs.n; i++) {
        rmtree(a->outdirs.v[i]);
        mkdirs_for(a->outdirs.v[i]);
    }
    char *lp = a->test ? xstrdup(a->outputs.v[0]) : logpath(a);
    mkdirs_for(lp);
    if (o->verbose) {
        Buf b = {0};
        for (int i = 0; i < a->argv.n; i++) bprintf(&b, "%s%s", i ? " " : "", a->argv.v[i]);
        fprintf(stderr, "%s\n", bstr(&b));
        free(b.p);
    }
    Strs env = {0};
    child_env(a, &env);
    Strs argv = {0};
    for (int i = 0; i < a->argv.n; i++) spush(&argv, a->argv.v[i]);
    spush_own(&argv, NULL);
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) die("fork: %s", strerror(errno));
    if (pid == 0) {
        int fd = open(lp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            close(fd);
        }
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) {
            dup2(nul, 0);
            close(nul);
        }
        extern char **environ;
        if (remote_on() && !a->nocache && remote_lookup(a)) child_restore(a);
        /* remote_exec: the action run elsewhere ($MICROBUILD_EXEC KEY: a worker's microbuild exec-spec), its result
           then a remote hit like any other; or the worker's log and exit status */
        if (a->remote_exec && getenv("MICROBUILD_EXEC") && remote_request() && !a->depfile && !a->nocache) {
            char kh[65];
            a->key = a->prekey;
            dig_hex(a->key, kh);
            if (rexec_spec(a, a->key)) {
                fprintf(stderr, "microbuild: %s: cannot put its spec in the remote cache\n", a->desc);
                _exit(2);
            }
            char *c = fmt("%s %s", getenv("MICROBUILD_EXEC"), kh);
            int rs = system(c);
            free(c);
            if (remote_lookup(a)) child_restore(a);
            Buf rr = {0}, lg = {0};
            int status = rs ? 1 : 2;
            if (remote_get_record("r", a->key, &rr)) {
                /* no result at all: the worker refused the spec (another toolchain, a key it could not recompute)
                   or never ran; the action runs here */
                fprintf(stderr, "microbuild: %s: no remote result (exit %d); running it here\n", a->desc, rs);
                goto local;
            }
            {
                Dig ld;
                char *lp2 = strstr(rr.p, "log ");
                sscanf(rr.p, "status %d", &status);
                if (lp2 && hex_dig(lp2 + 4, &ld) == 0 && (cas_has(ld) || remote_get_blob(ld) == 0) && cas_get_buf(ld, &lg) == 0)
                    fwrite(lg.p, 1, lg.n, stdout);
            }
            fprintf(stderr, "microbuild: %s ran remotely: exit %d\n", a->desc, status);
            fflush(NULL);
            _exit(status ? status : 1);
        }
    local:;
        pid_t cmd = fork();
        if (cmd == 0) {
            environ = env.v;
            execvp(argv.v[0], argv.v);
            fprintf(stderr, "microbuild: cannot run %s: %s\n", argv.v[0], strerror(errno));
            _exit(127);
        }
        int st = 0;
        while (cmd > 0 && waitpid(cmd, &st, 0) < 0 && errno == EINTR) {
        }
        if (cmd < 0 || WIFSIGNALED(st)) {
            if (cmd > 0) {
                signal(WTERMSIG(st), SIG_DFL);
                kill(getpid(), WTERMSIG(st));
            }
            _exit(126);
        }
        /* storing the outputs here, in parallel with the other actions, not in microbuild's loop */
        if (WEXITSTATUS(st) == 0 && !a->nocache) {
            Buf res = {0};
            int ok = 1;
            for (int i = 0; i < a->outputs.n && ok; i++) {
                Buf b = {0};
                struct stat sb;
                Dig d;
                char h[65];
                ok = stat(a->outputs.v[i], &sb) == 0 && readfile(a->outputs.v[i], &b) == 0 && cas_put_buf(b.p, b.n, &d) == 0;
                if (ok) {
                    dig_hex(d, h);
                    bprintf(&res, "%s %o\n", h, (unsigned)(sb.st_mode & 07777));
                }
                free(b.p);
            }
            char *rp = fmt("%s.res", a->log ? a->log : logpath(a));
            if (ok) writefile_atomic(rp, res.p, res.n, 0644);
            for (int i = 0; ok && remote_upload() && i < a->outputs.n; i++) remote_put_file(a->outputs.v[i]);
            if (ok && a->outdirs.n) {
                Buf tr = {0};
                for (int i = 0; ok && i < a->outdirs.n; i++) {
                    bprintf(&tr, "t %s\n", a->outdirs.v[i]);
                    ok = tree_store(a->outdirs.v[i], &tr) == 0;
                }
                char *tp = fmt("%s.tree", a->log ? a->log : logpath(a));
                if (ok) writefile_atomic(tp, tr.p ? tr.p : "", tr.n, 0644);
                if (ok && remote_upload())
                    for (char *q = tr.p; q && *q;) {
                        char *e = strchr(q, '\n');
                        if (!e) break;
                        if (q[0] == 'f' && e - q > 68) {
                            char *path = xstrndup(strchr(q + 67, ' ') + 1, (size_t)(e - strchr(q + 67, ' ') - 1));
                            remote_put_file(path);
                            free(path);
                        }
                        q = e + 1;
                    }
                free(tp);
                free(tr.p);
            }
        }
        _exit(WEXITSTATUS(st));
    }
    free(lp);
    for (int i = 0; i < env.n; i++) free(env.v[i]);
    free(env.v);
    for (int i = 0; i < argv.n; i++) free(argv.v[i]);
    free(argv.v);
    return pid;
}

/* a small open-addressing map from output path to action */
typedef struct { char **k; int *v; size_t cap; } Map;
static uint64_t h64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
    return h;
}
static void map_put(Map *m, const char *k, int v) {
    size_t i = h64(k) & (m->cap - 1);
    while (m->k[i]) i = (i + 1) & (m->cap - 1);
    m->k[i] = (char *)k;
    m->v[i] = v;
}
static int map_get(Map *m, const char *k) {
    size_t i = h64(k) & (m->cap - 1);
    while (m->k[i]) {
        if (!strcmp(m->k[i], k)) return m->v[i];
        i = (i + 1) & (m->cap - 1);
    }
    return -1;
}

static void print_log(const char *path, int full) {
    Buf b = {0};
    if (readfile(path, &b) == 0 && b.n) {
        if (!full && b.n > 20000) {
            fwrite(b.p + b.n - 20000, 1, 20000, stderr);
        } else fwrite(b.p, 1, b.n, stderr);
        if (b.p[b.n - 1] != '\n') fputc('\n', stderr);
    }
    free(b.p);
}

int run_graph(Ws *w, Graph *g, Opts *o) {
    ROOT = w->root;
    DRY = o->dry;
    setenv("MB_OUTDIR", w->outdir, 1);
    const char *keep[] = {"PATH", "HOME", "TMPDIR", NULL};
    for (int i = 0; keep[i]; i++) {
        const char *v = getenv(keep[i]);
        if (v) spush_own(&base_env, fmt("%s=%s", keep[i], v));
    }
    if (o->nice) setpriority(PRIO_PROCESS, 0, o->nice);
    /* edges: an input that is another action's output */
    Map m = {0};
    m.cap = 64;
    while (m.cap < (size_t)g->n * 8 + 64) m.cap *= 2;
    m.k = calloc(m.cap, sizeof *m.k);
    m.v = calloc(m.cap, sizeof *m.v);
    for (int i = 0; i < g->n; i++)
        for (int j = 0; j < g->a[i]->outputs.n; j++) map_put(&m, g->a[i]->outputs.v[j], i);
    /* out_dirs: an input inside one, or holding one, depends on its action */
    int *dirowner = NULL, ndir = 0;
    Strs dirs = {0};
    for (int i = 0; i < g->n; i++)
        for (int j = 0; j < g->a[i]->outdirs.n; j++) {
            spush(&dirs, g->a[i]->outdirs.v[j]);
            spush(&tree_skip, g->a[i]->outdirs.v[j]);
            dirowner = xrealloc(dirowner, (size_t)(ndir + 1) * sizeof *dirowner);
            dirowner[ndir++] = i;
        }
    for (int i = 0; i < g->n; i++) {
        Action *a = g->a[i];
        for (int j = 0; j < a->inputs.n + ndir * a->inputs.n; j++) {
            int p;
            if (j < a->inputs.n) p = map_get(&m, a->inputs.v[j]);
            else {
                int jj = (j - a->inputs.n) / ndir, k = (j - a->inputs.n) % ndir;
                const char *in = a->inputs.v[jj], *d = dirs.v[k];
                size_t li = strlen(in), ld = strlen(d);
                /* (holding one: only a source directory; another action's tree holds nested trees of later ones) */
                int holds = ld > li && !strncmp(in, d, li) && d[li] == '/' && map_get(&m, in) < 0 && sfind(&dirs, in) < 0;
                int under = (li > ld && !strncmp(in, d, ld) && in[ld] == '/') || holds || !strcmp(in, d);
                p = under ? dirowner[k] : -1;
            }
            if (p < 0 || p == i) continue;
            Action *pa = g->a[p];
            int dup = 0;
            for (int k = 0; k < pa->nrdeps; k++) dup |= pa->rdeps[k] == i;
            if (dup) continue;
            if (pa->nrdeps == pa->caprdeps) {
                pa->caprdeps = pa->caprdeps ? pa->caprdeps * 2 : 4;
                pa->rdeps = xrealloc(pa->rdeps, (size_t)pa->caprdeps * sizeof(int));
            }
            pa->rdeps[pa->nrdeps++] = i;
            a->ndeps_left++;
        }
    }
    Dig *up = NULL;
    const char **upns = NULL;
    int nup = 0, capup = 0, nremote = 0;
    int *ready = xmalloc((size_t)g->n * sizeof(int)), nready = 0, running = 0, done = 0, failed = 0, nrun = 0, nhit = 0, ntest_fail = 0;
    for (int i = 0; i < g->n; i++)
        if (!g->a[i]->ndeps_left) ready[nready++] = i;
    double t0 = now_s();
    int stop = 0;
    while (done + failed < g->n) {
        /* start what's ready: cache hits complete at once */
        while (nready && !stop && running < o->jobs) {
            Action *a = g->a[ready[--nready]];
            if (o->dry) {
                /* make -n: print what would run; what depends on it would run too */
                int would = a->state == 5;
                if (!would) {
                    char *missing = NULL;
                    int rs;
                    would = prekey(a, &a->prekey, &missing) || a->nocache || !lookup(a, &rs);
                    free(missing);
                }
                if (would) {
                    for (int i = 0; i < a->argv.n; i++) printf("%s%s", i ? " " : "", a->argv.v[i]);
                    printf("\n");
                    nrun++;
                } else nhit++;
                done++;
                for (int k = 0; k < a->nrdeps; k++) {
                    Action *r = g->a[a->rdeps[k]];
                    if (would) r->state = 5;
                    if (!--r->ndeps_left) ready[nready++] = a->rdeps[k];
                }
                continue;
            }
            char *missing = NULL;
            if (prekey(a, &a->prekey, &missing)) {
                fprintf(stderr, "microbuild: %s: the input %s is missing\n", a->desc, missing);
                a->state = 4;
                failed++;
                nrun++; /* (counted as run and failed) */
                if (!o->keep_going) stop = 1;
                continue;
            }
            int restore = 0;
            if (!a->nocache && lookup(a, &restore)) {
                if (restore) {
                    /* outputs from the content store: in a child, in parallel */
                    fflush(NULL);
                    pid_t pid = fork();
                    if (pid < 0) die("fork: %s", strerror(errno));
                    if (pid == 0) {
                        int r;
                        _exit(result_restore(a->key, a, &r) ? 1 : 0);
                    }
                    a->pid = pid;
                    a->state = 2;
                    a->restoring = 1;
                    running++;
                    continue;
                }
                a->state = 3;
                a->hit = 1;
                nhit++;
                done++;
                if (a->test) fprintf(stderr, "%s: passed (cached)\n", a->desc);
                for (int k = 0; k < a->nrdeps; k++)
                    if (!--g->a[a->rdeps[k]]->ndeps_left) ready[nready++] = a->rdeps[k];
                continue;
            }
            if (!strcmp(a->argv.v[0], "@copy")) {
                mkdirs_for(a->argv.v[2]);
                int r = copy_file(a->argv.v[1], a->argv.v[2]);
                if (!r) result_store(a->prekey, a);
                a->key = a->prekey;
                a->state = r ? 4 : 3;
                if (r) {
                    failed++;
                    fprintf(stderr, "microbuild: %s failed\n", a->desc);
                    if (!o->keep_going) stop = 1;
                } else {
                    done++;
                    nrun++;
                    for (int k = 0; k < a->nrdeps; k++)
                        if (!--g->a[a->rdeps[k]]->ndeps_left) ready[nready++] = a->rdeps[k];
                }
                continue;
            }
            a->pid = spawn(a, o);
            a->t0 = now_s();
            a->state = 2;
            running++;
        }
        if (!running) {
            if (nready && !stop) continue;
            break;
        }
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) {
            if (errno == EINTR) continue;
            die("waitpid: %s", strerror(errno));
        }
        Action *a = NULL;
        for (int i = 0; i < g->n; i++)
            if (g->a[i]->state == 2 && g->a[i]->pid == pid) a = g->a[i];
        if (!a) continue;
        running--;
        int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (a->restoring) {
            a->restoring = 0;
            if (!ok) {
                /* the store failed it: run the action */
                a->pid = spawn(a, o);
                a->t0 = now_s();
                running++;
                continue;
            }
            trust_outputs(a);
            a->state = 3;
            a->hit = 1;
            nhit++;
            done++;
            if (a->test) fprintf(stderr, "%s: passed (cached)\n", a->desc);
            for (int k = 0; k < a->nrdeps; k++)
                if (!--g->a[a->rdeps[k]]->ndeps_left) ready[nready++] = a->rdeps[k];
            continue;
        }
        nrun++;
        char *lp = a->test ? xstrdup(a->outputs.v[0]) : logpath(a);
        if (a->test) {
            fprintf(stderr, "%s: %s (%.1f s)\n", a->desc, ok ? "passed" : "FAILED", now_s() - a->t0);
            if (!ok) print_log(lp, 0);
        } else {
            if (!o->verbose && !o->quiet) fprintf(stderr, "%s\n", a->desc);
            print_log(lp, 1);
            unlink(lp);
        }
        free(lp);
        if (ok) {
            for (int i = 0; i < a->outputs.n && ok; i++)
                if (access(a->outputs.v[i], F_OK)) {
                    fprintf(stderr, "microbuild: %s did not write %s\n", a->desc, a->outputs.v[i]);
                    ok = 0;
                }
        }
        if (!ok) {
            if (!a->test) fprintf(stderr, "microbuild: %s failed (%s %d)\n", a->desc, WIFEXITED(st) ? "exit" : "signal",
                                  WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
            else ntest_fail++;
            a->state = 4;
            failed++;
            if (!a->test) {
                /* no half-written outputs left behind to look up to date */
                for (int i = 0; i < a->outputs.n; i++) unlink(a->outputs.v[i]);
            }
            if (!o->keep_going && !a->test) stop = 1;
            continue;
        }
        /* inputs unchanged while it ran? then cache it */
        Dig again;
        int stable = prekey(a, &again, NULL) == 0 && dig_eq(again, a->prekey);
        a->key = a->prekey;
        if (a->depfile) {
            Strs deps = {0};
            parse_depfile(a, &deps);
            if (fullkey(a->prekey, &deps, &a->key)) stable = 0;
            if (stable && !a->nocache) {
                Manifest old = man_read(a->prekey);
                man_write(a->prekey, &deps, &old);
            }
            for (int i = 0; i < deps.n; i++) free(deps.v[i]);
            free(deps.v);
        }
        int from_remote = 0;
        {
            char *mk = fmt("%s.remote", a->log ? a->log : logpath(a));
            if (unlink(mk) == 0) from_remote = 1, nremote++;
            free(mk);
        }
        if (!a->nocache && stable && result_store(a->key, a) == 0 && remote_upload() && !from_remote) {
            if (nup + 2 > capup) {
                capup = capup ? capup * 2 : 64;
                up = xrealloc(up, (size_t)capup * sizeof *up);
                upns = xrealloc(upns, (size_t)capup * sizeof *upns);
            }
            up[nup] = a->key;
            upns[nup++] = "a";
            if (a->depfile) {
                up[nup] = a->prekey;
                upns[nup++] = "m";
            }
        }
        else {
            char *rp = fmt("%s.res", a->log ? a->log : logpath(a));
            unlink(rp);
            free(rp);
        }
        if (a->nocache || !stable)
            for (int i = 0; i < a->outputs.n; i++) {
                Dig d;
                file_digest(a->outputs.v[i], &d, NULL);
            }
        a->state = 3;
        done++;
        for (int k = 0; k < a->nrdeps; k++)
            if (!--g->a[a->rdeps[k]]->ndeps_left) ready[nready++] = a->rdeps[k];
    }
    /* the records, after every blob: in -j processes */
    if (nup) {
        int per = (nup + o->jobs - 1) / o->jobs, kids = 0;
        fflush(NULL);
        for (int s0 = 0; s0 < nup; s0 += per) {
            pid_t pid = fork();
            if (pid == 0) {
                for (int k = s0; k < s0 + per && k < nup; k++) remote_put_record(upns[k], up[k]);
                _exit(0);
            }
            if (pid > 0) kids++;
        }
        while (kids > 0 && (wait(NULL) > 0 || errno == EINTR)) kids--;
        remote_flush();
    }
    free(up);
    free(upns);
    int notrun = g->n - done - failed;
    if (notrun && !failed)
        for (int i = 0; i < g->n; i++)
            if (g->a[i]->state == 0) /* waiting with nothing failed: a cycle */
                fprintf(stderr, "microbuild: %s waits on a dependency cycle\n", g->a[i]->desc ? g->a[i]->desc : g->a[i]->argv.v[0]);
    if (o->dry || (o->quiet && !failed && !notrun)) {
        free(ready);
        return 0;
    }
    fprintf(stderr, "microbuild: %d actions: %d cached, %d run%s", g->n, nhit, nrun - (failed - ntest_fail) - ntest_fail, "");
    if (nremote) fprintf(stderr, " (%d from the remote cache)", nremote);
    if (nup) fprintf(stderr, ", %d records uploaded", nup);
    if (failed) fprintf(stderr, ", %d failed", failed);
    if (notrun) fprintf(stderr, ", %d not run", notrun);
    fprintf(stderr, " (%.3f s)\n", now_s() - t0);
    free(ready);
    return failed || notrun ? 1 : 0;
}
