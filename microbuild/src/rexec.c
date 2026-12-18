/* Remote execution. An action marked remote_exec that misses both caches is described in a spec, a record of the
   remote cache (namespace "x", the action's key), its inputs put there as blobs; then $MICROBUILD_EXEC HEX runs
   somewhere (a coordinator job: `coord submit ... -- microbuild exec-spec`) and that machine's `microbuild exec-spec
   HEX` fetches the spec and the inputs into a scratch directory, runs the action, and puts its result record and
   outputs in the remote cache under the same key, so the client finds a remote hit, verified like any other. Its exit
   status and log also go up (namespace "r": "status N\nlog HEX\n"), so a failing remote test shows its log.
   The spec: "A len\nBYTES\n" per argv element, "E len\nBYTES\n" per declared env entry, "I HEX MODE PATH" per input
   file, "X HEX PATH" per input outside the workspace (a toolchain: the worker must have it, same digest), "O PATH"
   per output, "D PATH" per out_dir, "T len\nTOOL\n" the tool, "P len\nPATH\n" per input as the action lists it.
   The worker recomputes the action's key from the spec and what it fetched, and refuses a mismatch (exit 75, no
   result): a spec is a request, never a claim about a result. The client then runs the action itself. */
#include "mb.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

static void put_str(Buf *b, char tag, const char *s) { bprintf(b, "%c %zu\n%s\n", tag, strlen(s), s); }

/* the spec of an action whose inputs are already digested (prekey done); its input blobs put. 0: ok */
int rexec_spec(Action *a, Dig key) {
    remote_request_mode(1);
    Buf b = {0};
    for (int i = 0; i < a->argv.n; i++) put_str(&b, 'A', a->argv.v[i]);
    for (int i = 0; i < a->env.n; i++) put_str(&b, 'E', a->env.v[i]);
    if (a->tool) put_str(&b, 'T', a->tool);
    for (int i = 0; i < a->inputs.n; i++) put_str(&b, 'P', a->inputs.v[i]);
    int r = 0;
    for (int i = 0; i < a->inputs.n && !r; i++) {
        const char *p = a->inputs.v[i];
        struct stat st;
        if (stat(p, &st)) {
            if (sfind(&tree_skip, p) >= 0) continue; /* (an absent out_dir) */
            r = -1;
            break;
        }
        if (p[0] == '/') {
            Dig d;
            char h[65];
            if (file_digest(p, &d, NULL)) r = -1;
            dig_hex(d, h);
            bprintf(&b, "X %s %s\n", h, p);
            continue;
        }
        Buf t = {0};
        if (S_ISDIR(st.st_mode)) {
            if (tree_store(p, &t)) r = -1;
        } else {
            Dig d;
            char h[65];
            if (file_digest(p, &d, NULL)) r = -1;
            dig_hex(d, h);
            bprintf(&t, "f %s %o %s\n", h, (unsigned)(st.st_mode & 07777), p);
        }
        for (char *q = t.p; q && *q && !r;) {
            char *e = strchr(q, '\n');
            if (!e) break;
            if (q[0] == 'f' && e - q > 68) {
                char *path = strchr(q + 67, ' ') + 1;
                *e = 0;
                bprintf(&b, "I %.*s\n", (int)(e - q - 2), q + 2);
                if (remote_put_file(path)) r = -1;
                *e = '\n';
            }
            q = e + 1;
        }
        free(t.p);
    }
    for (int i = 0; i < a->outputs.n; i++) bprintf(&b, "O %s\n", a->outputs.v[i]);
    for (int i = 0; i < a->outdirs.n; i++) bprintf(&b, "D %s\n", a->outdirs.v[i]);
    if (!r) r = ac_put("x", key, b.p, b.n) || remote_put_record("x", key) || remote_flush();
    free(b.p);
    remote_request_mode(0);
    return r;
}

static int store_result(Dig key, Strs *outs, Strs *dirs, const char *log, int status) {
    Buf rec = {0};
    int r = 0;
    if (status == 0) {
        for (int i = 0; i < outs->n && !r; i++) {
            Buf b = {0};
            Dig d;
            struct stat st;
            char h[65];
            if (stat(outs->v[i], &st) || readfile(outs->v[i], &b) || cas_put_buf(b.p, b.n, &d)) r = -1;
            else {
                dig_hex(d, h);
                bprintf(&rec, "o %s %o %s\n", h, (unsigned)(st.st_mode & 07777), outs->v[i]);
                r = remote_put_file(outs->v[i]);
            }
            free(b.p);
        }
        for (int i = 0; i < dirs->n && !r; i++) {
            size_t at = rec.n;
            bprintf(&rec, "t %s\n", dirs->v[i]);
            r = tree_store(dirs->v[i], &rec);
            for (char *q = rec.p + at; !r && q && *q;) {
                char *e = strchr(q, '\n');
                if (!e) break;
                if (q[0] == 'f' && e - q > 68) {
                    char *path = xstrndup(strchr(q + 67, ' ') + 1, (size_t)(e - strchr(q + 67, ' ') - 1));
                    r = remote_put_file(path);
                    free(path);
                }
                q = e + 1;
            }
        }
        if (!r) r = ac_put("a", key, rec.p ? rec.p : "", rec.n) || remote_put_record("a", key);
    }
    Buf lb = {0}, rr = {0};
    Dig ld;
    char lh[65];
    readfile(log, &lb);
    cas_put_buf(lb.p ? lb.p : "", lb.n, &ld);
    dig_hex(ld, lh);
    remote_put_file(log);
    bprintf(&rr, "status %d\nlog %s\n", status, lh);
    if (ac_put("r", key, rr.p, rr.n) || remote_put_record("r", key) || remote_flush()) r = -1;
    free(lb.p);
    free(rr.p);
    free(rec.p);
    return r;
}

/* microbuild exec-spec HEX: the worker's side (the remote cache must be set: MICROBUILD_REMOTE, uploads on) */
int exec_spec_main(int argc, char **argv) {
    Dig key;
    if (argc < 1 || hex_dig(argv[0], &key)) {
        fputs("usage: microbuild exec-spec KEY\n", stderr);
        return 2;
    }
    const char *cd = getenv("MICROBUILD_CACHE");
    char *cdir = cd ? xstrdup(cd) : fmt("%s/.cache/microbuild", getenv("HOME") ? getenv("HOME") : "/tmp");
    store_open(cdir);
    Buf spec = {0};
    if (!remote_on() || !remote_upload() || remote_get_record("x", key, &spec)) {
        fprintf(stderr, "microbuild exec-spec: no spec %s in the remote cache (MICROBUILD_REMOTE, MICROBUILD_REMOTE_UPLOAD=1)\n", argv[0]);
        return 2;
    }
    char tmpl[] = "/tmp/mbexec.XXXXXX";
    const char *tdir = getenv("TMPDIR");
    char *wd = tdir ? fmt("%s/mbexec.XXXXXX", tdir) : xstrdup(tmpl);
    if (!mkdtemp(wd)) return 2;
    if (chdir(wd)) return 2;
    Strs args = {0}, env = {0}, outs = {0}, dirs = {0}, tool = {0}, ins = {0};
    int bad = 0;
    for (char *p = spec.p; p && *p && !bad;) {
        char *e = strchr(p, '\n');
        if (!e) break;
        if (p[0] == 'A' || p[0] == 'E' || p[0] == 'T' || p[0] == 'P') {
            size_t n = strtoul(p + 2, NULL, 10);
            spush_own(p[0] == 'A' ? &args : p[0] == 'E' ? &env : p[0] == 'T' ? &tool : &ins, xstrndup(e + 1, n));
            p = e + 1 + n + 1;
            continue;
        }
        *e = 0;
        if (p[0] == 'I') {
            Dig d;
            unsigned mode = 0;
            char *path = strchr(p + 67, ' ');
            path = path ? path + 1 : NULL;
            if (!path || hex_dig(p + 2, &d) || sscanf(p + 67, "%o", &mode) != 1) bad = 1;
            else {
                mkdirs_for(path);
                if ((!cas_has(d) && remote_get_blob(d)) || cas_get_file(d, path, (int)mode)) {
                    fprintf(stderr, "microbuild exec-spec: cannot get %s\n", path);
                    bad = 1;
                }
            }
        } else if (p[0] == 'X') {
            Dig want, have;
            const char *path = p + 67;
            if (hex_dig(p + 2, &want) || file_digest(path, &have, NULL) || memcmp(want.b, have.b, 32)) {
                fprintf(stderr, "microbuild exec-spec: %s is not here, or not the client's\n", path);
                bad = 1;
            }
        } else if (p[0] == 'O') {
            spush(&outs, p + 2);
            mkdirs_for(p + 2);
        } else if (p[0] == 'D') {
            spush(&dirs, p + 2);
            mkdirs_for(p + 2);
        }
        *e = '\n';
        p = e + 1;
    }
    free(spec.p);
    if (bad || !args.n) return 75;
    /* a spec is a request, not a claim: the key recomputed from it and the files fetched (and this machine's
       toolchain) must be the one asked for, or nothing is run and nothing stored */
    {
        Action w = {0};
        w.argv = args;
        w.env = env;
        w.outputs = outs;
        w.outdirs = dirs;
        w.inputs = ins;
        w.tool = tool.n ? tool.v[0] : NULL;
        Dig k2;
        if (action_key(&w, wd, &k2) || memcmp(k2.b, key.b, 32)) {
            fprintf(stderr, "microbuild exec-spec: the spec's key does not match what it describes here (another toolchain?): refused\n");
            return 75;
        }
    }
    /* the environment: this machine's PATH, HOME, TMPDIR, then the action's declared env */
    Strs cenv = {0};
    const char *keep[] = {"PATH", "HOME", "TMPDIR"};
    for (int i = 0; i < 3; i++)
        if (getenv(keep[i])) spush_own(&cenv, fmt("%s=%s", keep[i], getenv(keep[i])));
    for (int i = 0; i < env.n; i++) spush(&cenv, env.v[i]);
    spush_own(&cenv, NULL);
    spush_own(&args, NULL);
    const char *log = "mbexec.log";
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) dup2(fd, 1), dup2(fd, 2), close(fd);
        extern char **environ;
        environ = cenv.v;
        execvp(args.v[0], args.v);
        fprintf(stderr, "microbuild exec-spec: cannot run %s: %s\n", args.v[0], strerror(errno));
        _exit(127);
    }
    int st = 0;
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    int status = pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 126;
    /* a test's log is its output: the run's log is that file */
    for (int i = 0; i < outs.n; i++)
        if (strstr(outs.v[i], "/.mb/test/")) {
            Buf b = {0};
            readfile(log, &b);
            writefile_atomic(outs.v[i], b.p ? b.p : "", b.n, 0644);
            free(b.p);
        }
    int r = store_result(key, &outs, &dirs, log, status);
    if (chdir("/") == 0) rmtree(wd);
    store_close();
    fprintf(stderr, "microbuild exec-spec %s: exit %d%s\n", argv[0], status, r ? ", result NOT stored" : "");
    return r ? 2 : status;
}
