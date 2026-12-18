/* The remote cache: coordinator's HF-backed store, through one command (MICROBUILD_REMOTE, e.g. "coord cache"):
     REMOTE has [--key]               digests (or keys) on stdin; prints those present
     REMOTE get SHA FILE              a blob: content-addressed by the sha256 of its bytes (stored zstd by the remote)
     REMOTE put FILE                  prints its sha256
     REMOTE get --key KEY FILE        a record (action results, manifests): 64 hex, last write wins
     REMOTE put --key KEY FILE
   Reads are tried by an action's own process after a local miss (in parallel); writes only with
   MICROBUILD_REMOTE_UPLOAD=1 (trusted builders: results), outputs by the action's process, records at the end of the
   build. MICROBUILD_REMOTE_REQUEST=1 (any client): only what remote execution asks with, blobs and its spec ("x"). */
#include "mb.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *remote_cmd(void) {
    const char *r = getenv("MICROBUILD_REMOTE");
    return r && *r ? r : NULL;
}
int remote_on(void) { return remote_cmd() != NULL; }
int remote_upload(void) {
    const char *u = getenv("MICROBUILD_REMOTE_UPLOAD");
    return remote_on() && u && !strcmp(u, "1");
}
int remote_request(void) {
    const char *u = getenv("MICROBUILD_REMOTE_REQUEST");
    return remote_upload() || (remote_on() && u && !strcmp(u, "1"));
}
static int req_mode; /* rexec_spec: a request's puts (blobs, the "x" record) allowed with remote_request() */
void remote_request_mode(int on) { req_mode = on; }
static int may_put(const char *ns) { return remote_upload() || (req_mode && remote_request() && (!ns || !strcmp(ns, "x"))); }

/* sh -c "REMOTE args" with stdout to out (or /dev/null), stderr to /dev/null; the exit status */
static int run(const char *args, const char *out) {
    char *cmd;
    if (!strncmp(args, "COORD_CACHE_DEFER=1 ", 20)) cmd = fmt("COORD_CACHE_DEFER=1 %s%s", remote_cmd(), args + 20);
    else cmd = fmt("%s %s", remote_cmd(), args);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        FILE *f = freopen(out ? out : "/dev/null", "w", stdout);
        (void)f;
        f = freopen("/dev/null", "w", stderr);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    free(cmd);
    int st = 0;
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static char *tmpname(const char *what) {
    static unsigned seq;
    return fmt("%s/tmp/%s.%d.%u", cache_dir(), what, (int)getpid(), seq++);
}
/* the remote's name of a record: namespaced, so action results and manifests of one key don't collide */
static void rkey(const char *ns, Dig key, char out[65]) {
    char h[65];
    dig_hex(key, h);
    Sha s;
    sha_init(&s);
    sha_str(&s, "microbuild-record");
    sha_str(&s, ns);
    sha_str(&s, h);
    dig_hex(sha_final(&s), out);
}

int remote_get_record(const char *ns, Dig key, Buf *out) {
    if (!remote_on()) return -1;
    char rk[65];
    rkey(ns, key, rk);
    char *t = tmpname("rec");
    mkdirs_for(t);
    char *a = fmt("get --key %s '%s'", rk, t);
    int r = run(a, NULL);
    free(a);
    out->n = 0;
    if (r == 0) r = readfile(t, out);
    unlink(t);
    free(t);
    if (r == 0 && out->n) ac_put(ns, key, out->p, out->n); /* kept locally from now on */
    return r == 0 && out->n ? 0 : -1;
}
int remote_get_blob(Dig d) {
    if (!remote_on()) return -1;
    char h[65];
    dig_hex(d, h);
    char *t = tmpname("blob");
    mkdirs_for(t);
    char *a = fmt("get %s '%s'", h, t);
    int r = run(a, NULL);
    free(a);
    Buf b = {0};
    if (r == 0) r = readfile(t, &b);
    unlink(t);
    free(t);
    Dig got;
    if (r == 0 && !(cas_put_buf(b.p, b.n, &got) == 0 && dig_eq(got, d))) r = -1; /* a wrong blob is not kept */
    free(b.p);
    return r;
}
int remote_put_file(const char *path) {
    if (!may_put(NULL)) return 0;
    char *a = fmt("put '%s'", path);
    int r = run(a, NULL);
    free(a);
    return r;
}
int remote_put_record(const char *ns, Dig key) {
    if (!may_put(ns)) return ns && !strcmp(ns, "x") ? -1 : 0;
    Buf b = {0};
    if (ac_get(ns, key, &b)) return -1;
    char rk[65];
    rkey(ns, key, rk);
    char *t = tmpname("put");
    int r = writefile_atomic(t, b.p, b.n, 0644);
    free(b.p);
    if (!r) {
        /* (COORD_CACHE_DEFER: staged, not committed; remote_flush commits a build's records at once) */
        char *a = fmt("COORD_CACHE_DEFER=1  put --key %s '%s'", rk, t);
        r = run(a, NULL);
        free(a);
    }
    unlink(t);
    free(t);
    return r;
}
/* the end of a build's uploads: one commit of everything staged (the remote's flush) */
int remote_flush(void) {
    if (!may_put(NULL)) return 0;
    return run("flush", NULL);
}
