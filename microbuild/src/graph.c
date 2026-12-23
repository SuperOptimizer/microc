/* Rules to actions. Paths in actions are relative to the workspace root (the cwd of every action). Argument templates
   ($cc, $copts, $src, $out, $objs, $libs, $linkopts, $srcs) let a rule reproduce a Makefile's command lines exactly. */
#include "mb.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

Action *graph_new_action(Graph *g) {
    Action *a = xmalloc(sizeof *a);
    memset(a, 0, sizeof *a);
    a->id = g->n;
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 256;
        g->a = xrealloc(g->a, (size_t)g->cap * sizeof *g->a);
    }
    g->a[g->n++] = a;
    return a;
}

[[noreturn]] static void terr(Target *t, const char *m) { die("%s: %s(name = \"%s\"): %s", t->where, t->rule, t->name, m); }

static Val *attr(Target *t, const char *k) { return v_get(t->attrs, k); }
static const char *attr_str(Target *t, const char *k, const char *def) {
    Val *v = attr(t, k);
    if (!v || v->t == V_NONE) return def;
    if (v->t != V_STR) terr(t, fmt("%s must be a string", k));
    return v->s;
}
static int attr_bool(Target *t, const char *k, int def) {
    Val *v = attr(t, k);
    if (!v || v->t == V_NONE) return def;
    if (v->t != V_BOOL && v->t != V_INT) terr(t, fmt("%s must be True or False", k));
    return (int)v->i;
}
static long long attr_int(Target *t, const char *k, long long def) {
    Val *v = attr(t, k);
    if (!v || v->t == V_NONE) return def;
    if (v->t != V_INT) terr(t, fmt("%s must be an integer", k));
    return v->i;
}
/* a list of strings (a single string counts as a list of one) */
static void attr_strs(Target *t, const char *k, Strs *out) {
    Val *v = attr(t, k);
    if (!v || v->t == V_NONE) return;
    if (v->t == V_STR) {
        spush(out, v->s);
        return;
    }
    if (v->t != V_LIST) terr(t, fmt("%s must be a list", k));
    for (int i = 0; i < v->n; i++) {
        if (v->a[i]->t != V_STR) terr(t, fmt("%s must hold strings", k));
        spush(out, v->a[i]->s);
    }
}
static void dict_strs(Target *t, const char *k, const char *key, Strs *out) {
    Val *d = attr(t, k);
    if (!d || d->t == V_NONE) return;
    if (d->t != V_DICT) terr(t, fmt("%s must be a dict", k));
    Val *v = v_get(d, key);
    if (!v) return;
    if (v->t == V_STR) spush(out, v->s);
    else if (v->t == V_LIST)
        for (int i = 0; i < v->n; i++) spush(out, v->a[i]->s);
}

static int is_label(const char *s) { return s[0] == ':' || starts_with(s, "//"); }

static Graph *G;
static Ws *W;
static Strs outpaths; /* every output, to catch two actions writing one file */

static void analyse(Target *t);

/* a source attribute's entry: a file of the package, or a label's outputs */
static void resolve_srcs(Target *t, const char *k, Strs *out) {
    Strs s = {0};
    attr_strs(t, k, &s);
    for (int i = 0; i < s.n; i++) {
        if (is_label(s.v[i])) {
            Target *d = ws_find(W, s.v[i], t->pkg);
            if (!d) terr(t, fmt("no target %s", s.v[i]));
            analyse(d);
            for (int j = 0; j < d->outs.n; j++) spush(out, d->outs.v[j]);
        } else {
            char *j = path_join(t->pkg, s.v[i]);
            spush_own(out, path_norm(j));
            free(j);
        }
    }
}
static char *outpath(Target *t, const char *rel) {
    char *a = path_join(W->outdir, t->pkg);
    char *b = path_join(a, rel);
    char *n = path_norm(b);
    free(a);
    free(b);
    return n;
}
static void add_out(Action *a, Target *t, const char *p) {
    if (sfind(&outpaths, p) >= 0) terr(t, fmt("%s is the output of two actions", p));
    spush(&outpaths, p);
    spush(&a->outputs, p);
}

/* the compiler: a path (its install is the toolchain) or a label (a file built here: an input) */
static const char *resolve_cc(Target *t, Action *a) {
    const char *cc = attr_str(t, "cc", NULL);
    if (!cc) terr(t, "cc is required");
    if (is_label(cc)) {
        Target *d = ws_find(W, cc, t->pkg);
        if (!d) terr(t, fmt("no target %s", cc));
        analyse(d);
        if (d->outs.n != 1) terr(t, "cc must name a target with one output");
        if (a) spush(&a->inputs, d->outs.v[0]);
        return d->outs.v[0];
    }
    if (a) a->tool = xstrdup(cc);
    return cc;
}

/* expand a template: $cc $copts $src $srcs $out $objs $libs $linkopts */
static void expand(Strs *argv, Strs *tmpl, const char *cc, Strs *copts, const char *src, Strs *srcs, const char *out, Strs *objs,
                   Strs *libs, Strs *linkopts) {
    for (int i = 0; i < tmpl->n; i++) {
        const char *x = tmpl->v[i];
        Strs *l = !strcmp(x, "$copts") ? copts : !strcmp(x, "$srcs") ? srcs : !strcmp(x, "$objs") ? objs : !strcmp(x, "$libs") ? libs
                  : !strcmp(x, "$linkopts")                                                                              ? linkopts
                                                                                                                         : NULL;
        if (l) {
            for (int j = 0; j < l->n; j++) spush(argv, l->v[j]);
        } else if (!strcmp(x, "$cc")) spush(argv, cc);
        else if (!strcmp(x, "$src")) spush(argv, src);
        else if (!strcmp(x, "$out")) spush(argv, out);
        else if (!strcmp(x, "$copts") || !strcmp(x, "$srcs") || !strcmp(x, "$objs") || !strcmp(x, "$libs") || !strcmp(x, "$linkopts")) {
        } else spush(argv, x);
    }
}
static void tmpl_default(Target *t, const char *k, Strs *out, const char *const *def) {
    attr_strs(t, k, out);
    if (!out->n)
        for (; *def; def++) spush(out, *def);
}
static int has_mmd(Strs *s) {
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i], "-MMD") || !strcmp(s->v[i], "-MD")) return 1;
    return 0;
}
static char *swap_ext(const char *p, const char *ext) {
    const char *dot = strrchr(p, '.'), *sl = strrchr(p, '/');
    if (!dot || (sl && dot < sl)) return fmt("%s%s", p, ext);
    return fmt("%.*s%s", (int)(dot - p), p, ext);
}
static char *base(const char *p) {
    const char *s = strrchr(p, '/');
    return xstrdup(s ? s + 1 : p);
}

/* compile each source into an object: c_library, objects, c_binary */
static void compile_srcs(Target *t) {
    Strs srcs = {0}, copts = {0}, ctmpl = {0}, stmpl = {0}, inputs = {0};
    resolve_srcs(t, "srcs", &srcs);
    attr_strs(t, "copts", &copts);
    resolve_srcs(t, "inputs", &inputs);
    static const char *const cdef[] = {"$cc", "$copts", "-c", "$src", "-o", "$out", NULL};
    static const char *const sdef[] = {"$cc", "as", "-o", "$out", "$src", NULL};
    tmpl_default(t, "compile", &ctmpl, cdef);
    tmpl_default(t, "compile_s", &stmpl, sdef);
    const char *objdir = attr_str(t, "obj_dir", "");
    int flat = attr_bool(t, "flat", 0);
    for (int i = 0; i < srcs.n; i++) {
        const char *src = srcs.v[i];
        if (ends_with(src, ".h") || ends_with(src, ".inc")) continue;
        Action *a = graph_new_action(G);
        const char *cc = resolve_cc(t, a);
        /* the object: outdir/pkg/obj_dir/<path in the package or basename>.o */
        const char *inpkg = *t->pkg && starts_with(src, t->pkg) ? src + strlen(t->pkg) + 1 : src;
        if (starts_with(inpkg, W->outdir) && inpkg[strlen(W->outdir)] == '/') inpkg += strlen(W->outdir) + 1;
        char *rel = flat ? base(inpkg) : xstrdup(inpkg);
        char *r2 = path_join(objdir, rel);
        char *ro;
        const char *on = attr_str(t, "obj_name", NULL);
        if (on) { /* obj_name: the object's name, %s the source's stem ("%s.cu.o", "ultra_%s.o"), in obj_dir */
            char *b = base(inpkg), *dot = strrchr(b, '.');
            if (dot) *dot = 0;
            const char *pc = strstr(on, "%s");
            if (!pc) terr(t, "obj_name needs a %s");
            char *nm = fmt("%.*s%s%s", (int)(pc - on), on, b, pc + 2);
            ro = path_join(objdir, nm);
            free(nm);
            free(b);
        } else ro = swap_ext(r2, ".o");
        char *obj = outpath(t, ro);
        free(rel);
        free(r2);
        free(ro);
        /* the source's own extra flags: matched by its path in the package */
        Strs co = {0};
        for (int j = 0; j < copts.n; j++) spush(&co, copts.v[j]);
        dict_strs(t, "per_src_copts", inpkg, &co);
        int asm_ = ends_with(src, ".s") || ends_with(src, ".S");
        expand(&a->argv, asm_ ? &stmpl : &ctmpl, cc, &co, src, NULL, obj, NULL, NULL, NULL);
        spush(&a->inputs, src);
        for (int j = 0; j < inputs.n; j++) spush(&a->inputs, inputs.v[j]);
        Strs extra = {0};
        dict_strs(t, "per_src_inputs", inpkg, &extra);
        for (int j = 0; j < extra.n; j++) {
            char *p = path_join(t->pkg, extra.v[j]);
            spush_own(&a->inputs, path_norm(p));
            free(p);
        }
        add_out(a, t, obj);
        if (!asm_ && has_mmd(&co)) {
            a->depfile = swap_ext(obj, ".d");
            add_out(a, t, a->depfile);
        }
        a->desc = fmt("CC %s", src);
        spush(&t->objs, obj);
        free(obj);
    }
}

static void link_inputs(Target *t, Strs *objs, Strs *libs) {
    Strs l = {0};
    attr_strs(t, "objs", &l);
    for (int i = 0; i < l.n; i++) {
        Target *d = ws_find(W, l.v[i], t->pkg);
        if (!d) terr(t, fmt("no target %s", l.v[i]));
        analyse(d);
        for (int j = 0; j < d->objs.n; j++) spush(objs, d->objs.v[j]);
    }
    Strs dl = {0};
    attr_strs(t, "deps", &dl);
    for (int i = 0; i < dl.n; i++) {
        Target *d = ws_find(W, dl.v[i], t->pkg);
        if (!d) terr(t, fmt("no target %s", dl.v[i]));
        analyse(d);
        for (int j = 0; j < d->outs.n; j++) spush(libs, d->outs.v[j]);
    }
}

static void rule_c(Target *t) {
    int bin = !strcmp(t->rule, "c_binary"), lib = !strcmp(t->rule, "c_library");
    int onestep = bin && attr_bool(t, "onestep", 0);
    if (!onestep) compile_srcs(t);
    if (!bin && !lib) {
        for (int i = 0; i < t->objs.n; i++) spush(&t->outs, t->objs.v[i]);
        return;
    }
    Action *a = graph_new_action(G);
    const char *cc = resolve_cc(t, a);
    Strs copts = {0}, linkopts = {0}, objs = {0}, libs = {0}, tmpl = {0}, srcs = {0};
    attr_strs(t, "copts", &copts);
    attr_strs(t, "linkopts", &linkopts);
    if (onestep) resolve_srcs(t, "srcs", &srcs);
    for (int i = 0; i < t->objs.n; i++) spush(&objs, t->objs.v[i]);
    link_inputs(t, &objs, &libs);
    const char *file = attr_str(t, "out", lib ? fmt("lib%s.a", t->name) : t->name);
#ifdef __mcc_windows__ /* (a program is started by its name with .exe there) */
    if (bin && (strlen(file) < 4 || strcmp(file + strlen(file) - 4, ".exe"))) file = fmt("%s.exe", file);
#endif
    char *out = outpath(t, file);
    if (lib) {
        static const char *const def[] = {"$cc", "ar", "$out", "$objs", NULL};
        tmpl_default(t, "ar", &tmpl, def);
        a->desc = fmt("AR %s", out);
    } else {
        static const char *const def[] = {"$cc", "$copts", "-o", "$out", "$objs", "$libs", "$linkopts", NULL};
        static const char *const def1[] = {"$cc", "$copts", "-o", "$out", "$srcs", "$libs", "$linkopts", NULL};
        tmpl_default(t, "link", &tmpl, onestep ? def1 : def);
        a->desc = fmt("LD %s", out);
        Strs extra = {0};
        resolve_srcs(t, "inputs", &extra);
        for (int i = 0; i < extra.n; i++) spush(&a->inputs, extra.v[i]);
    }
    expand(&a->argv, &tmpl, cc, &copts, NULL, &srcs, out, &objs, &libs, &linkopts);
    for (int i = 0; i < srcs.n; i++) spush(&a->inputs, srcs.v[i]);
    for (int i = 0; i < objs.n; i++) spush(&a->inputs, objs.v[i]);
    for (int i = 0; i < libs.n; i++) spush(&a->inputs, libs.v[i]);
    add_out(a, t, out);
    if (onestep && has_mmd(&copts)) {
        size_t stem = strlen(out); /* (mcc's name for it: an extension's place, x.exe's is x.d) */
        if (stem > 4 && !strcmp(out + stem - 4, ".exe")) stem -= 4;
        a->depfile = fmt("%.*s.d", (int)stem, out);
        add_out(a, t, a->depfile);
    }
    spush(&t->outs, out);
    free(out);
}

static char *subst(const char *s, const char *k, const char *v) {
    Buf b = {0};
    size_t kl = strlen(k);
    while (*s) {
        if (!strncmp(s, k, kl)) {
            bputs(&b, v);
            s += kl;
        } else bputc(&b, *s++);
    }
    return bstr(&b);
}
static char *join(Strs *s) {
    Buf b = {0};
    for (int i = 0; i < s->n; i++) {
        if (i) bputc(&b, ' ');
        bputs(&b, s->v[i]);
    }
    return bstr(&b);
}

/* gen: a declared command. cmd is a list (argv) or a string (sh -c) with $(SRCS) $(OUTS) $(OUT) $(OUT_DIR) */
static void rule_gen(Target *t) {
    Action *a = graph_new_action(G);
    Strs srcs = {0}, outs = {0}, tools = {0};
    resolve_srcs(t, "srcs", &srcs);
    resolve_srcs(t, "tools", &tools);
    Strs o = {0};
    attr_strs(t, "outs", &o);
    for (int i = 0; i < o.n; i++) spush_own(&outs, outpath(t, o.v[i]));
    char *od = outpath(t, "");
    char *S = join(&srcs), *O = join(&outs);
    Val *cmd = attr(t, "cmd");
    if (cmd && cmd->t == V_STR) {
        char *c1 = subst(cmd->s, "$(SRCS)", S), *c2 = subst(c1, "$(OUTS)", O), *c3 = subst(c2, "$(OUT)", outs.n ? outs.v[0] : ""),
             *c4 = subst(c3, "$(OUT_DIR)", od);
        spush(&a->argv, "/bin/sh");
        spush(&a->argv, "-c");
        spush(&a->argv, c4);
        a->shell = 1;
    } else if (cmd && cmd->t == V_LIST) {
        for (int i = 0; i < cmd->n; i++) {
            const char *x = cmd->a[i]->s;
            if (is_label(x)) {
                Strs r = {0};
                Target *d = ws_find(W, x, t->pkg);
                if (!d) terr(t, fmt("no target %s", x));
                analyse(d);
                for (int j = 0; j < d->outs.n; j++) {
                    spush(&a->argv, d->outs.v[j]);
                    spush(&a->inputs, d->outs.v[j]);
                }
                (void)r;
            } else {
                char *c1 = subst(x, "$(SRCS)", S), *c2 = subst(c1, "$(OUTS)", O), *c3 = subst(c2, "$(OUT)", outs.n ? outs.v[0] : ""),
                     *c4 = subst(c3, "$(OUT_DIR)", od);
                spush(&a->argv, c4);
            }
        }
    } else terr(t, "cmd is required");
    Val *env = attr(t, "env");
    if (env && env->t == V_DICT)
        for (int i = 0; i < env->n; i++) spush_own(&a->env, fmt("%s=%s", env->k[i]->s, env->a[i]->s));
    for (int i = 0; i < srcs.n; i++) spush(&a->inputs, srcs.v[i]);
    for (int i = 0; i < tools.n; i++) spush(&a->inputs, tools.v[i]);
    for (int i = 0; i < outs.n; i++) {
        add_out(a, t, outs.v[i]);
        spush(&t->outs, outs.v[i]);
    }
    /* out_dirs: directories the command writes whole (a script's install tree): removed before it runs, stored
       file by file after, restored whole */
    Strs od2 = {0};
    attr_strs(t, "out_dirs", &od2);
    for (int i = 0; i < od2.n; i++) {
        char *d = outpath(t, od2.v[i]);
        if (sfind(&outpaths, d) >= 0) terr(t, fmt("%s is the output of two actions", d));
        spush(&outpaths, d);
        spush(&a->outdirs, d);
        spush(&t->outs, d);
        free(d);
    }
    if (!a->outputs.n && !a->outdirs.n) terr(t, "outs or out_dirs is required");
    a->nocache = !attr_bool(t, "cache", 1);
    a->remote_exec = attr_bool(t, "remote_exec", 0);
    a->desc = fmt("GEN %s:%s", t->pkg, t->name);
}

/* test: runs cmd; its output is the log. shards = N runs N actions with MB_SHARD / MB_SHARDS */
static void rule_test(Target *t) {
    int shards = (int)attr_int(t, "shards", 1);
    Val *cmd = attr(t, "cmd");
    if (!cmd || cmd->t != V_LIST) terr(t, "cmd must be a list");
    Strs data = {0};
    resolve_srcs(t, "data", &data);
    resolve_srcs(t, "tools", &data); /* (programs the test runs from outside the workspace: their content is keyed) */
    for (int s = 0; s < shards; s++) {
        Action *a = graph_new_action(G);
        for (int i = 0; i < cmd->n; i++) {
            const char *x = cmd->a[i]->s;
            if (is_label(x)) {
                Target *d = ws_find(W, x, t->pkg);
                if (!d) terr(t, fmt("no target %s", x));
                analyse(d);
                for (int j = 0; j < d->outs.n; j++) {
                    spush(&a->argv, d->outs.v[j]);
                    spush(&a->inputs, d->outs.v[j]);
                }
            } else spush(&a->argv, x);
        }
        for (int i = 0; i < data.n; i++) spush(&a->inputs, data.v[i]);
        Val *env = attr(t, "env");
        if (env && env->t == V_DICT)
            for (int i = 0; i < env->n; i++) spush_own(&a->env, fmt("%s=%s", env->k[i]->s, env->a[i]->s));
        if (shards > 1) {
            spush_own(&a->env, fmt("MB_SHARD=%d", s));
            spush_own(&a->env, fmt("MB_SHARDS=%d", shards));
        }
        char *log = shards > 1 ? fmt(".mb/test/%s/%s.%d.log", t->pkg, t->name, s) : fmt(".mb/test/%s/%s.log", t->pkg, t->name);
        char *lp = path_join(W->outdir, log);
        char *n = path_norm(lp);
        add_out(a, t, n);
        spush(&t->outs, n);
        a->log = xstrdup(n);
        a->test = 1;
        a->nocache = !attr_bool(t, "cache", 1);
        a->remote_exec = attr_bool(t, "remote_exec", 0);
        a->desc = shards > 1 ? fmt("TEST %s:%s (shard %d/%d)", t->pkg, t->name, s + 1, shards) : fmt("TEST %s:%s", t->pkg, t->name);
        free(log);
        free(lp);
        free(n);
    }
}

/* copy: srcs to out_dir (flat), done inside microbuild */
static void rule_copy(Target *t) {
    Strs srcs = {0};
    resolve_srcs(t, "srcs", &srcs);
    const char *od = attr_str(t, "out_dir", "");
    for (int i = 0; i < srcs.n; i++) {
        Action *a = graph_new_action(G);
        char *b = base(srcs.v[i]);
        char *r = path_join(od, b);
        char *o = outpath(t, r);
        spush(&a->argv, "@copy");
        spush(&a->argv, srcs.v[i]);
        spush(&a->argv, o);
        spush(&a->inputs, srcs.v[i]);
        add_out(a, t, o);
        spush(&t->outs, o);
        a->desc = fmt("CP %s", o);
        free(b);
        free(r);
        free(o);
    }
}

/* install: the outputs of srcs (files, links, whole out_dir trees) copied to dest, a directory outside the
   workspace (make's install / desk-install), each at its path without strip_prefix (default build/<pkg>). Never
   cached (dest is not the workspace's), but a file already there with the same contents is left alone. Its output:
   build/.mb/install/<pkg>/<name>.list, what it installed. dest empty: an error when the target is built. */
static void rule_install(Target *t) {
    Strs srcs = {0};
    resolve_srcs(t, "srcs", &srcs);
    const char *dest = attr_str(t, "dest", "");
    char *defstrip = outpath(t, "");
    const char *strip = attr_str(t, "strip_prefix", defstrip);
    char *ln = fmt(".mb/install/%s/%s.list", t->pkg, t->name), *lp = path_join(W->outdir, ln), *list = path_norm(lp);
    Action *a = graph_new_action(G);
    if (*dest) {
        spush(&a->argv, mb_self);
        spush(&a->argv, "install-files");
        spush(&a->argv, list);
        spush(&a->argv, dest);
        spush(&a->argv, strip);
        for (int i = 0; i < srcs.n; i++) spush(&a->argv, srcs.v[i]);
    } else {
        spush(&a->argv, "/bin/sh");
        spush(&a->argv, "-c");
        spush_own(&a->argv, fmt("echo 'install %s: no dest (DEST=...)' >&2; exit 2", t->name));
    }
    for (int i = 0; i < srcs.n; i++) spush(&a->inputs, srcs.v[i]);
    a->tool = *dest ? xstrdup(mb_self) : NULL;
    a->nocache = 1;
    add_out(a, t, list);
    spush(&t->outs, list);
    a->desc = fmt("INSTALL %s:%s -> %s", t->pkg, t->name, dest);
    free(defstrip), free(ln), free(lp), free(list);
}

/* gpu_kernel: each .cu in srcs, for each GPU in archs (mcc's --cuda-arch: "1200a", "1000a", "1030a", "890"), compiled by
   cc (an mcc) with --ptx-out: <stem>.<arch>.o and <stem>.<arch>.ptx; then the PTX to <stem>.<arch>.cubin by sass:
   "own" (default: pxtool elf, our own SASS; SASS_SM from the arch) or "ptxas" (NVIDIA's, ptxas = its path: a
   reference). copts: mcc's flags; pxtool, ptxas: a path or a label. Every step its own action, keyed by content. */
static void rule_gpu(Target *t) {
    Strs srcs = {0}, archs = {0}, copts = {0};
    resolve_srcs(t, "srcs", &srcs);
    attr_strs(t, "archs", &archs);
    attr_strs(t, "copts", &copts);
    if (!archs.n) spush(&archs, "1200a");
    const char *sass = attr_str(t, "sass", "own");
    int own = !strcmp(sass, "own");
    if (!own && strcmp(sass, "ptxas")) terr(t, "sass is \"own\" or \"ptxas\"");
    const char *tool = own ? attr_str(t, "pxtool", NULL) : attr_str(t, "ptxas", "ptxas");
    if (!tool) terr(t, "sass = \"own\" needs pxtool (sassy's, a path or a label)");
    char *toolp = NULL, *toolin = NULL;
    if (is_label(tool)) {
        Target *d = ws_find(W, tool, t->pkg);
        if (!d) terr(t, fmt("no target %s", tool));
        analyse(d);
        if (d->outs.n != 1) terr(t, fmt("%s must have one output", tool));
        toolp = xstrdup(d->outs.v[0]);
        toolin = toolp;
    } else toolp = xstrdup(tool);
    for (int i = 0; i < srcs.n; i++) {
        const char *src = srcs.v[i];
        char *b = base(src), *dot = strrchr(b, '.');
        if (dot) *dot = 0;
        for (int k = 0; k < archs.n; k++) {
            const char *A = archs.v[k];
            char *on = fmt("%s.%s.o", b, A), *pn = fmt("%s.%s.ptx", b, A), *cn = fmt("%s.%s.cubin", b, A);
            char *obj = outpath(t, on), *ptx = outpath(t, pn), *cub = outpath(t, cn);
            Action *a = graph_new_action(G);
            const char *cc = resolve_cc(t, a);
            spush(&a->argv, cc);
            for (int j = 0; j < copts.n; j++) spush(&a->argv, copts.v[j]);
            spush_own(&a->argv, fmt("--cuda-arch=%s", A));
            spush_own(&a->argv, fmt("--ptx-out=%s", ptx));
            spush(&a->argv, "-c");
            spush(&a->argv, src);
            spush(&a->argv, "-o");
            spush(&a->argv, obj);
            spush(&a->inputs, src);
            Strs extra = {0};
            resolve_srcs(t, "inputs", &extra);
            for (int j = 0; j < extra.n; j++) spush(&a->inputs, extra.v[j]);
            add_out(a, t, obj);
            add_out(a, t, ptx);
            a->desc = fmt("PTX %s", ptx);
            Action *c = graph_new_action(G);
            if (own) {
                /* SASS_SM: the arch's number without its last digit ("1200a" -> 120) */
                char num[16] = "";
                size_t n = strspn(A, "0123456789");
                if (n >= 2 && n < sizeof num) memcpy(num, A, n - 1), num[n - 1] = 0;
                spush(&c->argv, toolp);
                spush(&c->argv, "elf");
                spush(&c->argv, cub);
                spush(&c->argv, ptx);
                spush_own(&c->env, fmt("SASS_SM=%s", num));
            } else {
                char num[16] = "";
                size_t n = strspn(A, "0123456789");
                if (n >= 2 && n < sizeof num) memcpy(num, A, n - 1), num[n - 1] = 0;
                spush(&c->argv, toolp);
                spush_own(&c->argv, fmt("-arch=sm_%s%s", num, A[n] ? A + n : ""));
                spush(&c->argv, ptx);
                spush(&c->argv, "-o");
                spush(&c->argv, cub);
            }
            if (toolin) spush(&c->inputs, toolin);
            else c->tool = xstrdup(toolp);
            spush(&c->inputs, ptx);
            add_out(c, t, cub);
            c->desc = fmt("SASS %s", cub);
            spush(&t->outs, cub);
            free(on), free(pn), free(cn), free(obj), free(ptx), free(cub);
        }
        free(b);
    }
}

/* rootfs_image: a root file system's tar, made by cmd (a /bin/sh command, hermetic: the declared env only, no
   network), then an OCI image layout of it (microbuild oci). $(TAR): the tar cmd writes; $(SRCS), $(OUT_DIR).
   srcs, tools: its inputs; lock: the lockfile whose hash the manifest carries (and which is an input); arch
   (default amd64); epoch: SOURCE_DATE_EPOCH for the builder (default 0). Outputs: <name>.tar and <name>.oci/
   (oci-layout, index.json, blobs/sha256/..., <name>.tar.zst: a link to the layer). */
static void rule_rootfs(Target *t) {
    Val *cmd = attr(t, "cmd");
    if (!cmd || cmd->t != V_STR) terr(t, "cmd must be a string (a /bin/sh command that writes $(TAR))");
    Strs srcs = {0}, tools = {0};
    resolve_srcs(t, "srcs", &srcs);
    resolve_srcs(t, "tools", &tools);
    char *tn = fmt("%s.tar", t->name), *on = fmt("%s.oci", t->name);
    char *tar = outpath(t, tn), *oci = outpath(t, on), *od = outpath(t, "");
    const char *lock = attr_str(t, "lock", NULL);
    char *lockp = lock ? path_norm(path_join(t->pkg, lock)) : NULL;
    char lh[65] = "";
    if (lockp && lock_hash(lockp, lh)) terr(t, fmt("cannot read the lockfile %s", lockp));
    Action *a = graph_new_action(G);
    char *S = join(&srcs);
    char *c1 = subst(cmd->s, "$(SRCS)", S), *c2 = subst(c1, "$(TAR)", tar), *c3 = subst(c2, "$(OUT_DIR)", od);
    spush(&a->argv, "/bin/sh");
    spush(&a->argv, "-c");
    spush(&a->argv, c3);
    a->shell = 1;
    Val *env = attr(t, "env");
    if (env && env->t == V_DICT)
        for (int i = 0; i < env->n; i++) spush_own(&a->env, fmt("%s=%s", env->k[i]->s, env->a[i]->s));
    spush_own(&a->env, fmt("SOURCE_DATE_EPOCH=%s", attr_str(t, "epoch", "0")));
    for (int i = 0; i < srcs.n; i++) spush(&a->inputs, srcs.v[i]);
    for (int i = 0; i < tools.n; i++) spush(&a->inputs, tools.v[i]);
    if (lockp) spush(&a->inputs, lockp);
    add_out(a, t, tar);
    a->desc = fmt("ROOTFS %s:%s", t->pkg, t->name);
    Action *b = graph_new_action(G);
    spush(&b->argv, mb_self);
    spush(&b->argv, "oci");
    spush(&b->argv, tar);
    spush(&b->argv, oci);
    spush(&b->argv, t->name);
    spush(&b->argv, attr_str(t, "arch", "amd64"));
    if (lockp) spush_own(&b->argv, fmt("org.superoptimizer.lock=sha256:%s", lh));
    b->tool = xstrdup(mb_self);
    spush(&b->inputs, tar);
    if (sfind(&outpaths, oci) >= 0) terr(t, fmt("%s is the output of two actions", oci));
    spush(&outpaths, oci);
    spush(&b->outdirs, oci);
    b->desc = fmt("OCI %s", oci);
    spush(&t->outs, tar);
    spush(&t->outs, oci);
    free(tn), free(on), free(tar), free(oci), free(od), free(S), free(c1), free(c2), free(lockp);
}

/* c_binaries: one binary per source, compiled and linked in one step (make's `bin/%: %.c lib.a`): out is the source's
   path in the package without its extension, under out_dir */
static void rule_c_binaries(Target *t) {
    Strs srcs = {0};
    resolve_srcs(t, "srcs", &srcs);
    for (int i = 0; i < srcs.n; i++) {
        const char *src = srcs.v[i];
        const char *inpkg = *t->pkg && starts_with(src, t->pkg) ? src + strlen(t->pkg) + 1 : src;
        char *rel = swap_ext(inpkg, "");
        char *o = path_join(attr_str(t, "out_dir", ""), rel);
        Target *b = xmalloc(sizeof *b);
        *b = *t;
        memset(&b->outs, 0, sizeof b->outs);
        memset(&b->objs, 0, sizeof b->objs);
        b->rule = "c_binary";
        b->name = fmt("%s/%s", t->name, rel);
        b->attrs = v_new(V_DICT);
        Val *pv = t->attrs;
        for (int k = 0; k < pv->n; k++)
            if (strcmp(pv->k[k]->s, "srcs") && strcmp(pv->k[k]->s, "out_dir")) {
                v_push(b->attrs, pv->a[k]);
                b->attrs->k[b->attrs->n - 1] = pv->k[k];
            }
        Val *sv = v_list();
        v_push(sv, v_str(src));
        v_push(b->attrs, sv);
        b->attrs->k[b->attrs->n - 1] = v_str("srcs");
        Val *ov = v_str(o);
        v_push(b->attrs, ov);
        b->attrs->k[b->attrs->n - 1] = v_str("out");
        Val *one = v_new(V_BOOL);
        one->i = 1;
        v_push(b->attrs, one);
        b->attrs->k[b->attrs->n - 1] = v_str("onestep");
        /* srcs are already package paths: make them relative again for resolve_srcs */
        if (*t->pkg) sv->a[0] = v_str(inpkg);
        rule_c(b);
        for (int k = 0; k < b->outs.n; k++) spush(&t->outs, b->outs.v[k]);
        free(rel);
        free(o);
    }
}

static void rule_group(Target *t) {
    Strs srcs = {0};
    resolve_srcs(t, !strcmp(t->rule, "alias") ? "actual" : "srcs", &srcs);
    for (int i = 0; i < srcs.n; i++) spush(&t->outs, srcs.v[i]);
}

static void analyse(Target *t) {
    if (t->analysed == 2) return;
    if (t->analysed == 1) terr(t, "a dependency cycle");
    t->analysed = 1;
    if (!strcmp(t->rule, "c_library") || !strcmp(t->rule, "objects") || !strcmp(t->rule, "c_binary")) rule_c(t);
    else if (!strcmp(t->rule, "c_binaries")) rule_c_binaries(t);
    else if (!strcmp(t->rule, "gen")) rule_gen(t);
    else if (!strcmp(t->rule, "test")) rule_test(t);
    else if (!strcmp(t->rule, "copy")) rule_copy(t);
    else if (!strcmp(t->rule, "rootfs_image")) rule_rootfs(t);
    else if (!strcmp(t->rule, "gpu_kernel")) rule_gpu(t);
    else if (!strcmp(t->rule, "install")) rule_install(t);
    else if (!strcmp(t->rule, "filegroup") || !strcmp(t->rule, "alias")) rule_group(t);
    else terr(t, "this rule is not implemented yet");
    t->analysed = 2;
}

void graph_add_target(Ws *w, Graph *g, Target *t) {
    W = w;
    G = g;
    analyse(t);
}
