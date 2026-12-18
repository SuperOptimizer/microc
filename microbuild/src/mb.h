/* microbuild: one header for the whole tool. */
#ifndef MB_H
#define MB_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define MB_FORMAT "mb1" /* in every key: bump when the meaning of a key changes */

/* util.c */
typedef struct { char *p; size_t n, cap; } Buf;
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *fmt(const char *f, ...);
void bput(Buf *b, const void *p, size_t n);
void bputs(Buf *b, const char *s);
void bputc(Buf *b, char c);
void bprintf(Buf *b, const char *f, ...);
char *bstr(Buf *b); /* NUL-terminated, the buffer keeps ownership */
[[noreturn]] void die(const char *f, ...);
void warn(const char *f, ...);
int readfile(const char *path, Buf *out); /* 0 ok, -1 missing/err */
int writefile_atomic(const char *path, const void *p, size_t n, int mode);
int mkdirs(const char *dir);             /* mkdir -p */
int mkdirs_for(const char *path);        /* mkdir -p of the parent */
char *path_join(const char *a, const char *b);
char *path_dir(const char *p);
char *path_norm(const char *p);          /* drop ./ and x/../ */
int starts_with(const char *s, const char *pre);
int ends_with(const char *s, const char *suf);
double now_s(void);
int64_t now_ns(void);

/* string vector */
typedef struct { char **v; int n, cap; } Strs;
void spush(Strs *s, const char *x); /* copies */
void spush_own(Strs *s, char *x);
int sfind(const Strs *s, const char *x);

/* sha256.c */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t nbuf; } Sha;
typedef struct { uint8_t b[32]; } Dig;
void sha_init(Sha *s);
void sha_update(Sha *s, const void *p, size_t n);
void sha_str(Sha *s, const char *str); /* the string and its NUL: unambiguous field */
Dig sha_final(Sha *s);
Dig sha_buf(const void *p, size_t n);
void dig_hex(Dig d, char out[65]);
int hex_dig(const char *h, Dig *d);
int dig_eq(Dig a, Dig b);

/* store.c: the stat cache, the content store (CAS) and the action cache (AC) */
void store_open(const char *cache_dir);
void store_close(void);
int file_digest(const char *path, Dig *d, int *mode); /* through the stat cache; -1 missing */
int file_fresh(const char *path, Dig want);           /* the file is there with that digest (stat-cache only when possible) */
void statcache_put(const char *path, Dig d);
int tree_digest(const char *dir, Dig *d);
int rmtree(const char *path);
extern Strs tree_skip;
int tree_store(const char *dir, Buf *out);         /* after we wrote the file ourselves */
int cas_put_file(const char *path, Dig *d);           /* store the file, gives its digest */
int cas_has(Dig d);
int cas_get_file(Dig d, const char *path, int mode); /* write the blob to path (atomic) */
int cas_put_buf(const void *p, size_t n, Dig *d);
int cas_get_buf(Dig d, Buf *out);
int ac_get(const char *ns, Dig key, Buf *out); /* small records, zstd'd: ns "a" action results, "m" manifests */
int ac_put(const char *ns, Dig key, const void *p, size_t n);
const char *cache_dir(void);
void cache_touch_blob(Dig d);
void cache_touch_ac(const char *ns, Dig d);
int64_t cache_gc(int64_t max, int verbose);
void cache_autogc(int64_t max);

/* remote.c */
int remote_on(void);
int remote_upload(void);
int remote_get_record(const char *ns, Dig key, Buf *out);
int remote_get_blob(Dig d);
int remote_put_file(const char *path);
int remote_flush(void);
int remote_request(void);
void remote_request_mode(int on);
int remote_put_record(const char *ns, Dig key);

/* lang.c: the build-file language */
enum { V_NONE, V_BOOL, V_INT, V_STR, V_LIST, V_DICT };
typedef struct Val Val;
struct Val { int t; long long i; char *s; Val **a; Val **k; int n, cap; };
Val *v_new(int t);
Val *v_str(const char *s);
Val *v_list(void);
void v_push(Val *l, Val *x);
Val *v_get(Val *d, const char *key); /* dict lookup, NULL if absent */

typedef struct Target Target;
struct Target {
    char *pkg;   /* package dir relative to the workspace, "" for the root */
    char *name;
    char *rule;
    Val *attrs;  /* dict */
    int analysed;
    Strs outs;   /* default outputs (workspace-relative) */
    Strs objs;   /* object files, for c_library / objects */
    int file;    /* a source file, not a rule */
    char *where; /* file:line of the call */
};

typedef struct {
    char *root;      /* the workspace (absolute) */
    char *outdir;    /* where outputs go, relative to root (default "build") */
    char *platform;  /* the target platform, for select() */
    char *host;      /* the host platform */
    Target **t; int nt, capt;
    Strs pkgs_loaded;
    Strs buildfiles; /* every file whose content shaped the graph (BUILD files) */
} Ws;
void ws_load_pkg(Ws *w, const char *pkg);
Target *ws_find(Ws *w, const char *label, const char *from_pkg); /* loads the package when needed */
char *label_canon(const char *label, const char *from_pkg);

/* glob.c */
void glob_expand(const char *root, const char *pkg, Val *include, Val *exclude, Val *out);

/* graph.c: rules to actions */
typedef struct Action Action;
struct Action {
    int id;
    char *desc;      /* short: "CC src/x.c" */
    Strs argv;
    Strs env;        /* NAME=value, in the key */
    Strs inputs;     /* workspace-relative or absolute */
    Strs outputs;    /* workspace-relative */
    int remote_exec; /* run by $MICROBUILD_EXEC on a miss of both caches (rexec.c) */
    Strs outdirs;    /* directory outputs: the whole tree (gen's out_dirs) */
    char *depfile;   /* -MMD output to read discovered inputs from, or NULL */
    char *tool;      /* the toolchain path (argv[0] resolved): its identity enters the key */
    int shell;       /* argv is {"sh","-c",cmd} */
    int test;        /* a test: outputs are the log; failure doesn't stop the build */
    int nocache;
    int pool;        /* 0 any */
    /* run state */
    int ndeps_left;
    int *rdeps; int nrdeps, caprdeps;
    int state;       /* 0 wait, 1 ready, 2 running, 3 done, 4 failed */
    Dig prekey, key;
    pid_t pid;
    char *log;
    double t0;
    int hit;
    int restoring; /* a child is restoring its outputs from the cache */
};
typedef struct { Action **a; int n, cap; } Graph;
void graph_add_target(Ws *w, Graph *g, Target *t);
Action *graph_new_action(Graph *g);

/* exec.c */
typedef struct { int jobs; int verbose; int keep_going; int explain; int nice; int dry; int quiet; } Opts;
int run_graph(Ws *w, Graph *g, Opts *o);
Dig tool_identity(const char *tool);
int lock_hash(const char *path, char hex[65]);
int oci_main(int argc, char **argv);
int install_main(int argc, char **argv);
int exec_spec_main(int argc, char **argv);
int rexec_spec(Action *a, Dig key);
int action_key(Action *a, const char *root, Dig *out);
extern char *mb_self;
Dig host_cpu_id(void);

#endif
