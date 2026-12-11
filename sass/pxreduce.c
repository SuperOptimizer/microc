/* pxreduce: shrink a differential PTX case (own SASS against ptxas) to a small one that fails the same way.

   usage: pxreduce [-v] [-K] [-t SECONDS] [-p PREDICATE] CASEDIR

   CASEDIR holds k.ptx (one .entry; .u64 buffer pointers, then scalars) and case.txt (lines: entry, grid x y z,
   block x y z, smem N, seed N, model exact|ulp, buf i bytes seed|zero|file:<name>, scalar i type value, out i, and an
   optional predicate), with any file:<name> inputs beside them. The predicate (case.txt's, -p's, else pxdiff.sh) is run
   as `PREDICATE DIR` (`sh PREDICATE DIR` for a .sh): exit 0 the two sides agree, 1 they differ, 2 the case is invalid;
   on 1 it prints `out <i> idx <n> own <hex> ref <hex> <model>`. A smaller case is kept only when the predicate exits 1
   with the same out <i> and <model> as the original, and a fault (idx -1) only for a fault (idx and the values may
   move otherwise), so the reduction does not drift into another bug (a value that differs into a kernel that runs off
   its end, with ret dropped); a predicate that prints no signature (a crash-only check) is matched on its exit status alone.

   The passes, repeated until a round changes nothing:
     1. delete instructions (and labels): halves, then quarters, ... then one at a time (ddmin)
     2. delete basic blocks: a label and what follows it up to the next label
     3. drop @%p guards, then replace source registers with 0 (0f00000000 / 0d0... for %f / %fd)
     4. shrink the case: each buffer's bytes, the grid and the block halved while the failure stays (not with -K,
        which keeps the launch and the buffers: a buffer smaller than the kernel indexes is read and written out of
        bounds, a divergence of its own; a block's threads stay a multiple of 32 if they were, for full-mask .sync)
   Barriers are never deleted (a candidate keeps the original's count of bar/barrier lines): without one, a race
   between warps differs on its own.
     5. drop parameters the body no longer names (case.txt's indices renumbered), shrink .reg %x<N> counts
   The work is on copies: CASEDIR.min/ is the result (updated at every step kept, so an interrupted run leaves the
   smallest case so far), CASEDIR.min.try/ the candidate (removed at the end). */
#include <dirent.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    char **l;
    int n, cap;
} Lines;

static Lines ptx, cas;           /* the smallest case so far */
static char *mind, *tryd, *pred; /* CASEDIR.min, CASEDIR.min.try, the predicate */
static char sig_model[64];
static int sig_out = -1, sig_fault, has_sig, tmo = 300, verbose, keep_launch, nbar0;
static int pred_fault; /* the last verdict's idx was -1: a side faults, rather than writes another value */
static long ntry, nkeep;

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "pxreduce: out of memory\n");
        exit(2);
    }
    return p;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    return (char *)memcpy(xmalloc(n), s, n);
}

static char *cat3(const char *a, const char *b, const char *c)
{
    size_t na = strlen(a), nb = strlen(b), nc = strlen(c);
    char *r = (char *)xmalloc(na + nb + nc + 1);
    memcpy(r, a, na);
    memcpy(r + na, b, nb);
    memcpy(r + na + nb, c, nc + 1);
    return r;
}

static void push(Lines *L, char *s)
{
    if (L->n == L->cap) {
        char **nl;
        L->cap = L->cap ? 2 * L->cap : 256;
        nl = (char **)xmalloc((size_t)L->cap * sizeof(char *));
        if (L->n)
            memcpy(nl, L->l, (size_t)L->n * sizeof(char *));
        free(L->l);
        L->l = nl;
    }
    L->l[L->n++] = s;
}

static void lfree(Lines *L)
{
    int i;
    for (i = 0; i < L->n; i++)
        free(L->l[i]);
    L->n = 0;
}

static void lcopy(Lines *d, const Lines *s)
{
    int i;
    lfree(d);
    for (i = 0; i < s->n; i++)
        push(d, xstrdup(s->l[i]));
}

static int readlines(const char *path, Lines *L)
{
    FILE *f = fopen(path, "r");
    char buf[8192];
    if (!f)
        return 0;
    while (fgets(buf, sizeof buf, f)) {
        size_t n = strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
            buf[--n] = 0;
        push(L, xstrdup(buf));
    }
    fclose(f);
    return 1;
}

static void writelines(const char *dir, const char *name, const Lines *L)
{
    char *p = cat3(dir, "/", name);
    FILE *f = fopen(p, "w");
    int i;
    if (!f) {
        fprintf(stderr, "pxreduce: cannot write %s\n", p);
        exit(2);
    }
    for (i = 0; i < L->n; i++)
        fprintf(f, "%s\n", L->l[i]);
    fclose(f);
    free(p);
}

/* every regular file of the case directory into another (the file:<name> inputs) */
static void copydir(const char *from, const char *to)
{
    DIR *d = opendir(from);
    struct dirent *e;
    if (!d || (mkdir(to, 0777) && access(to, W_OK))) {
        fprintf(stderr, "pxreduce: cannot copy %s to %s\n", from, to);
        exit(2);
    }
    while ((e = readdir(d)) != 0) {
        char *a = cat3(from, "/", e->d_name), *b = cat3(to, "/", e->d_name), buf[65536];
        struct stat st;
        if (!stat(a, &st) && S_ISREG(st.st_mode)) {
            FILE *i = fopen(a, "rb"), *o = fopen(b, "wb");
            size_t n;
            if (!i || !o) {
                fprintf(stderr, "pxreduce: cannot copy %s\n", a);
                exit(2);
            }
            while ((n = fread(buf, 1, sizeof buf, i)) > 0)
                fwrite(buf, 1, n, o);
            fclose(i);
            fclose(o);
        }
        free(a);
        free(b);
    }
    closedir(d);
}

static const char *skipws(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

/* the predicate's verdict on a directory: its exit status, the signature it printed */
static int run_pred(const char *dir, int *out, char *model)
{
    char *cmd, *of = cat3(dir, "/", ".pxreduce.out"), line[1024];
    size_t n = strlen(pred);
    int st, r;
    FILE *f;
    cmd = (char *)xmalloc(strlen(pred) + 2 * strlen(dir) + 64);
    sprintf(cmd, "timeout %d %s'%s' '%s' > '%s' 2>/dev/null", tmo, n > 3 && !strcmp(pred + n - 3, ".sh") ? "sh " : "",
            pred, dir, of);
    st = system(cmd);
    free(cmd);
    r = WIFEXITED(st) ? WEXITSTATUS(st) : 3;
    *out = -1;
    model[0] = 0;
    if ((f = fopen(of, "r")) != 0) {
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "out ", 4)) {
                char *t, *last = 0;
                *out = atoi(line + 4);
                pred_fault = strstr(line, " idx -1 ") != 0;
                for (t = strtok(line, " \t\n"); t; t = strtok(0, " \t\n"))
                    last = t;
                if (last && strlen(last) < 64)
                    strcpy(model, last);
                break;
            }
        fclose(f);
        remove(of);
    }
    free(of);
    return r;
}


/* ---- registers read before any write (the reduction must not make the case read garbage) ----
   A candidate in which an instruction reads a register (one the .reg lines declare) that no instruction at an
   earlier line writes is not a case: both sides compute with whatever the register holds, and a fault on one side
   is no bug (the 700 of a conv kernel reduced to stores through undefined addresses). The original's own uses are
   the limit: if the original has such a read, the check is off. */
#define RG_MAX 4096
static void body_range(const Lines *L, int *b, int *e);
static int is_label(const char *s);
static int is_ins(const char *s);
static char rg_vec[64][16], rg_one[256][32]; /* the declared %name<N> prefixes, the declared single names */
static int rg_nvec, rg_none, rg_check = 1;

static int rg_declared(const char *n, size_t len)
{
    size_t k = len;
    int i;
    while (k > 0 && n[k - 1] >= '0' && n[k - 1] <= '9')
        k--;
    if (k < len)
        for (i = 0; i < rg_nvec; i++)
            if (strlen(rg_vec[i]) == k && !strncmp(rg_vec[i], n, k))
                return 1;
    for (i = 0; i < rg_none; i++)
        if (strlen(rg_one[i]) == len && !strncmp(rg_one[i], n, len))
            return 1;
    return 0;
}

static void rg_decls(const Lines *L)
{
    int i;
    rg_nvec = rg_none = 0;
    for (i = 0; i < L->n; i++) {
        const char *s = skipws(L->l[i]), *q;
        if (strncmp(s, ".reg", 4))
            continue;
        for (q = s; (q = strchr(q, '%')) != 0;) {
            const char *a = ++q;
            while (*q && (isalnum((unsigned char)*q) || *q == '_' || *q == '$'))
                q++;
            if (*q == '<' && rg_nvec < 64 && q - a < 16) {
                memcpy(rg_vec[rg_nvec], a, (size_t)(q - a));
                rg_vec[rg_nvec++][q - a] = 0;
            } else if (rg_none < 256 && q - a < 32 && q > a) {
                memcpy(rg_one[rg_none], a, (size_t)(q - a));
                rg_one[rg_none++][q - a] = 0;
            }
        }
    }
}

/* the registers of instruction s (one the .reg lines declare): each with whether the instruction writes it (the
   destination, outside [..]) or reads it (the guard, every other operand, an address). The op's name goes to op.
   Returns the count (at most max). */
typedef struct {
    const char *a;
    int len, def;
} Rg;
static int ins_regs(const char *s, char *op, size_t opsz, Rg *r, int max)
{
    const char *q, *ops, *end;
    int nodef, depth = 0, indest = 0, inbr = 0, seen_op = 0, n = 0;
    size_t k;
    end = strchr(s, ';');
    if (!end)
        end = s + strlen(s);
    q = s;
    if (*q == '@') /* the guard: read */
        while (*q && *q != ' ' && *q != '\t')
            q++;
    q = skipws(q);
    for (k = 0; q[k] && q[k] != ' ' && q[k] != '\t' && q[k] != ';' && k < opsz - 1; k++)
        op[k] = q[k];
    op[k] = 0;
    ops = q + k;
    nodef = !strncmp(op, "st", 2) || !strncmp(op, "red", 3) || !strncmp(op, "bar", 3) || !strncmp(op, "bra", 3) ||
            !strncmp(op, "ret", 3) || !strncmp(op, "exit", 4) || !strncmp(op, "trap", 4) || !strncmp(op, "cp.", 3) ||
            !strncmp(op, "prefetch", 8) || !strncmp(op, "fence", 5) || !strncmp(op, "membar", 6) ||
            !strncmp(op, "mbarrier.init", 13) || !strncmp(op, "mbarrier.arrive", 15) || !strncmp(op, "griddep", 7) ||
            !strncmp(op, "setmaxnreg", 10) || !strncmp(op, "call", 4);
    for (q = s; q < end; q++) {
        if (q == ops) {
            seen_op = 1;
            indest = !nodef;
        }
        if (*q == '{')
            depth++;
        else if (*q == '}')
            depth--;
        else if (*q == '[')
            inbr++;
        else if (*q == ']')
            inbr--;
        else if (*q == ',' && !depth && !inbr && seen_op)
            indest = 0;
        if (*q == '%') {
            const char *a = q + 1, *z = a;
            while (z < end && (isalnum((unsigned char)*z) || *z == '_' || *z == '$'))
                z++;
            q = z - 1;
            if (!rg_declared(a, (size_t)(z - a)) || n >= max)
                continue;
            r[n].a = a;
            r[n].len = (int)(z - a);
            r[n++].def = seen_op && indest && !inbr;
        }
    }
    return n;
}

static int rg_same(const char *a, int n, const char *b)
{
    return strlen(b) == (size_t)n && !strncmp(a, b, (size_t)n);
}

/* 1: every read register was written at an earlier line */
static int rg_ok(const Lines *L)
{
    static char def[RG_MAX][32];
    int nd = 0, b, e, i;
    body_range(L, &b, &e);
    for (i = b; i < e; i++) {
        const char *s = skipws(L->l[i]);
        char op[64];
        Rg r[64];
        int n, j, d;
        if (!is_ins(s) || is_label(s))
            continue;
        n = ins_regs(s, op, sizeof op, r, 64);
        for (j = 0; j < n; j++) {
            int found = 0;
            if (r[j].def)
                continue;
            for (d = 0; d < nd && !found; d++)
                found = rg_same(r[j].a, r[j].len, def[d]);
            if (!found)
                return 0;
        }
        for (j = 0; j < n; j++)
            if (r[j].def && nd < RG_MAX && r[j].len < 32) {
                memcpy(def[nd], r[j].a, (size_t)r[j].len);
                def[nd++][r[j].len] = 0;
            }
    }
    return 1;
}

/* ---- no dead loads (a fault the reference's dead-code elimination hides is no case) ----
   ptxas deletes a load whose value nothing uses, even at -O0; ours may keep it. A reduction of a fault that drops
   the load's users ends at a load from a garbage address that only our side executes (the 700 of a conv kernel
   reduced to an unused ld.global from 0). So in the reduction of a fault, every ld* but ld.param must be live: its destination read, transitively, by
   something with an effect (a store, a branch, a barrier, ...), by register name, ignoring the order of lines.
   The original's own dead loads are the limit: if it has one, the check is off. */
static int dl_check = 1;
static int dl_ok(const Lines *L)
{
    static char live[RG_MAX][32];
    static unsigned char ilive[1 << 16];
    int nl = 0, b, e, i, j, changed = 1;
    body_range(L, &b, &e);
    if (e - b > (int)sizeof ilive)
        return 1;
    memset(ilive, 0, sizeof ilive);
    while (changed) {
        changed = 0;
        for (i = b; i < e; i++) {
            const char *s = skipws(L->l[i]);
            char op[64];
            Rg r[64];
            int n, root, ndef = 0, use = 0, d;
            if (ilive[i - b] || !is_ins(s) || is_label(s))
                continue;
            n = ins_regs(s, op, sizeof op, r, 64);
            for (j = 0; j < n; j++)
                if (r[j].def) {
                    ndef++;
                    for (d = 0; d < nl && !use; d++)
                        use = rg_same(r[j].a, r[j].len, live[d]);
                }
            root = !ndef && strncmp(op, "ld", 2) && strncmp(op, "mov", 3);
            if (!root && !use)
                continue;
            ilive[i - b] = 1;
            changed = 1;
            for (j = 0; j < n; j++) {
                int found = 0;
                if (r[j].def || r[j].len >= 32)
                    continue;
                for (d = 0; d < nl && !found; d++)
                    found = rg_same(r[j].a, r[j].len, live[d]);
                if (!found && nl < RG_MAX) {
                    memcpy(live[nl], r[j].a, (size_t)r[j].len);
                    live[nl++][r[j].len] = 0;
                }
            }
        }
    }
    for (i = b; i < e; i++) {
        const char *s = skipws(L->l[i]);
        if (*s == '@')
            while (*s && *s != ' ' && *s != '\t')
                s++;
        s = skipws(s);
        if (!ilive[i - b] && !strncmp(s, "ld", 2) && strncmp(s, "ld.param", 8) && is_ins(L->l[i]))
            return 0;
    }
    return 1;
}

/* the barrier instructions (bar.*, barrier.*) of the body */
static int count_bar(const Lines *L)
{
    int b, e, i, n = 0;
    body_range(L, &b, &e);
    for (i = b; i < e; i++) {
        const char *s = skipws(L->l[i]);
        if (*s == '@')
            while (*s && *s != ' ' && *s != '\t')
                s++;
        s = skipws(s);
        n += !strncmp(s, "bar.", 4) || !strncmp(s, "barrier.", 8);
    }
    return n;
}

/* does the candidate (p, c) fail the same way? If so it becomes the smallest case. */
static int try_case(Lines *p, Lines *c, int new_out)
{
    int out, r;
    char model[64];
    ntry++;
    if (rg_check && !rg_ok(p))
        return 0;
    if (count_bar(p) < nbar0)
        return 0;
    if (dl_check && has_sig && sig_fault && !dl_ok(p))
        return 0;
    writelines(tryd, "k.ptx", p);
    writelines(tryd, "case.txt", c);
    r = run_pred(tryd, &out, model);
    if (r != 1 || (has_sig && (out != new_out || strcmp(model, sig_model) || pred_fault != sig_fault)))
        return 0;
    nkeep++;
    if (p != &ptx)
        lcopy(&ptx, p);
    if (c != &cas)
        lcopy(&cas, c);
    sig_out = new_out;
    writelines(mind, "k.ptx", &ptx);
    writelines(mind, "case.txt", &cas);
    return 1;
}

/* ---- the PTX ---- */

/* the lines of the entry's body: after the '{' that follows .entry, up to its '}' */
static void body_range(const Lines *L, int *b, int *e)
{
    int i, depth = 0, in = 0;
    *b = *e = L->n;
    for (i = 0; i < L->n; i++) {
        const char *s = skipws(L->l[i]), *q;
        if (!in && strstr(s, ".entry"))
            in = 1;
        if (!in)
            continue;
        for (q = s; *q && !(q[0] == '/' && q[1] == '/'); q++)
            if (*q == '{') {
                if (!depth++ && *b == L->n)
                    *b = i + 1;
            } else if (*q == '}' && depth && !--depth) {
                *e = i;
                return;
            }
    }
}

static int is_label(const char *s)
{
    size_t n;
    s = skipws(s);
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        n--;
    return n > 1 && s[n - 1] == ':' && s[0] != '.' && s[0] != '/';
}

/* an instruction or a label of the body (not a declaration, a brace or a comment) */
static int is_ins(const char *s)
{
    s = skipws(s);
    return *s && *s != '.' && *s != '{' && *s != '}' && !(s[0] == '/' && s[1] == '/');
}

static void without(const Lines *L, const char *del, Lines *out)
{
    int i;
    lfree(out);
    for (i = 0; i < L->n; i++)
        if (!del[i])
            push(out, xstrdup(L->l[i]));
}

/* pass 1: ddmin over the body's instructions and labels */
static int pass_ins(void)
{
    int changed = 0, chunk, b, e, i, k, n, *idx;
    Lines t = {0, 0, 0};
    char *del;
    body_range(&ptx, &b, &e);
    idx = (int *)xmalloc((size_t)(e - b + 1) * sizeof(int));
    n = 0;
    for (i = b; i < e; i++)
        if (is_ins(ptx.l[i]))
            idx[n++] = i;
    for (chunk = n / 2 > 0 ? n / 2 : 1; chunk >= 1; chunk /= 2) {
        for (k = 0; k < n;) {
            int m = k + chunk < n ? chunk : n - k;
            del = (char *)xmalloc((size_t)ptx.n);
            memset(del, 0, (size_t)ptx.n);
            for (i = 0; i < m; i++)
                del[idx[k + i]] = 1;
            without(&ptx, del, &t);
            free(del);
            if (try_case(&t, &cas, sig_out)) {
                int j;
                changed = 1;
                if (verbose)
                    fprintf(stderr, "pxreduce: -%d lines (%d left)\n", m, ptx.n);
                /* the kept indices past the deleted run move down by m */
                for (j = k + m; j < n; j++)
                    idx[j - m] = idx[j] - m;
                n -= m;
            } else
                k += m;
        }
        if (chunk == 1)
            break;
    }
    free(idx);
    lfree(&t);
    free(t.l);
    return changed;
}

/* pass 2: a label with the block it starts, up to the next label or the body's end */
static int pass_blocks(void)
{
    int changed = 0, b, e, i, j;
    Lines t = {0, 0, 0};
    char *del;
    body_range(&ptx, &b, &e);
    for (i = b; i < e; i++) {
        if (!is_label(ptx.l[i]))
            continue;
        for (j = i + 1; j < e && !is_label(ptx.l[j]); j++)
            ;
        del = (char *)xmalloc((size_t)ptx.n);
        memset(del, 0, (size_t)ptx.n);
        memset(del + i, 1, (size_t)(j - i));
        without(&ptx, del, &t);
        free(del);
        if (try_case(&t, &cas, sig_out)) {
            changed = 1;
            body_range(&ptx, &b, &e);
            i--;
        }
    }
    lfree(&t);
    free(t.l);
    return changed;
}

static void set_line(Lines *t, int i, char *s)
{
    lcopy(t, &ptx);
    free(t->l[i]);
    t->l[i] = s;
}

/* pass 3: drop guards, then replace each source register with a constant */
static int pass_operands(void)
{
    int changed = 0, b, e, i;
    Lines t = {0, 0, 0};
    body_range(&ptx, &b, &e);
    for (i = b; i < e; i++) {
        const char *s = skipws(ptx.l[i]), *ops;
        int k, nop;
        if (!is_ins(s) || is_label(s))
            continue;
        if (*s == '@') { /* @%p bra L; -> bra L; */
            const char *q = s;
            while (*q && *q != ' ' && *q != '\t')
                q++;
            set_line(&t, i, cat3("\t", skipws(q), ""));
            if (try_case(&t, &cas, sig_out)) {
                changed = 1;
                s = skipws(ptx.l[i]);
            }
        }
        /* the operands: after the opcode, split at the commas outside [] and {} */
        for (k = 1;; k++) {
            const char *p = s, *o0, *o1;
            int depth = 0;
            char rep[32], *ns;
            size_t np;
            if (*p == '@')
                while (*p && *p != ' ' && *p != '\t')
                    p++;
            p = skipws(p);
            while (*p && *p != ' ' && *p != '\t' && *p != ';')
                p++;
            ops = skipws(p);
            /* operand k (0 is the destination, or a store's address) */
            for (o0 = ops, p = ops, nop = 0; *p && *p != ';'; p++) {
                if (*p == '[' || *p == '{')
                    depth++;
                else if ((*p == ']' || *p == '}') && depth)
                    depth--;
                else if (*p == ',' && !depth) {
                    if (nop++ == k)
                        break;
                    o0 = p + 1;
                }
            }
            if (nop < k)
                break;
            o1 = p;
            o0 = skipws(o0);
            while (o1 > o0 && (o1[-1] == ' ' || o1[-1] == '\t'))
                o1--;
            if (o1 - o0 < 2 || *o0 != '%' || memchr(o0, '[', (size_t)(o1 - o0)) || memchr(o0, '{', (size_t)(o1 - o0)))
                continue;
            if (o0[1] == 'p')
                continue; /* a predicate: no immediate */
            if (o0[1] == 'f' && o0[2] == 'd')
                strcpy(rep, "0d0000000000000000");
            else if (o0[1] == 'f')
                strcpy(rep, "0f00000000");
            else if (o0[1] == 'h')
                continue;
            else
                strcpy(rep, "0");
            np = (size_t)(o0 - ptx.l[i]);
            ns = (char *)xmalloc(np + strlen(rep) + strlen(o1) + 1);
            memcpy(ns, ptx.l[i], np);
            strcpy(ns + np, rep);
            strcat(ns, o1);
            set_line(&t, i, ns);
            if (try_case(&t, &cas, sig_out)) {
                changed = 1;
                s = skipws(ptx.l[i]);
            }
        }
    }
    lfree(&t);
    free(t.l);
    return changed;
}

/* ---- the case ---- */

/* pass 4: buffers, grid and block halved while the failure stays */
static int pass_case(void)
{
    int changed = 0, i, d;
    Lines t = {0, 0, 0};
    if (keep_launch)
        return 0;
    for (i = 0; i < cas.n; i++) {
        const char *s = skipws(cas.l[i]);
        if (!strncmp(s, "buf ", 4)) {
            for (;;) {
                int bi;
                long bytes;
                char rest[512], ns[600];
                if (sscanf(skipws(cas.l[i]), "buf %d %ld %511[^\n]", &bi, &bytes, rest) != 3 || bytes <= 4)
                    break;
                sprintf(ns, "buf %d %ld %s", bi, (bytes / 2 + 3) & ~3L, rest);
                lcopy(&t, &cas);
                free(t.l[i]);
                t.l[i] = xstrdup(ns);
                if (!try_case(&ptx, &t, sig_out))
                    break;
                changed = 1;
            }
        } else if (!strncmp(s, "grid ", 5) || !strncmp(s, "block ", 6)) {
            for (d = 0; d < 3; d++)
                for (;;) {
                    long v[3];
                    char w[8], ns[128];
                    if (sscanf(skipws(cas.l[i]), "%7s %ld %ld %ld", w, &v[0], &v[1], &v[2]) != 4 || v[d] <= 1)
                        break;
                    if (!strcmp(w, "block") && (v[0] * v[1] * v[2]) % 32 == 0 && (v[0] * v[1] * v[2] / v[d] * (v[d] / 2)) % 32)
                        break; /* whole warps stay whole */
                    v[d] /= 2;
                    sprintf(ns, "%s %ld %ld %ld", w, v[0], v[1], v[2]);
                    lcopy(&t, &cas);
                    free(t.l[i]);
                    t.l[i] = xstrdup(ns);
                    if (!try_case(&ptx, &t, sig_out))
                        break;
                    changed = 1;
                }
        }
    }
    lfree(&t);
    free(t.l);
    return changed;
}

/* is name (a whole word) in the line? */
static int names(const char *line, const char *name)
{
    size_t n = strlen(name);
    const char *p;
    for (p = strstr(line, name); p; p = strstr(p + 1, name)) {
        int a = p == line ? 0 : (p[-1] == '_' || p[-1] == '$' || (p[-1] >= '0' && p[-1] <= '9') ||
                                 ((p[-1] | 32) >= 'a' && (p[-1] | 32) <= 'z'));
        char c = p[n];
        int z = c == '_' || c == '$' || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z');
        if (!a && !z)
            return 1;
    }
    return 0;
}

/* pass 5: parameters the body no longer names (case.txt renumbered), and the .reg counts */
static int pass_params(void)
{
    int changed = 0, i, j, b, e, p, np = 0, ent = -1;
    Lines t = {0, 0, 0}, tc = {0, 0, 0};
    body_range(&ptx, &b, &e);
    for (i = 0; i < b && ent < 0; i++)
        if (strstr(ptx.l[i], ".entry"))
            ent = i;
    for (i = ent < 0 ? b : ent, p = 0; i < b; i++) {
        char name[256];
        const char *s = strstr(ptx.l[i], ".param"), *q;
        size_t n;
        int used = 0, isout = 0;
        if (!s)
            continue;
        /* the name: the last word of the declaration */
        q = s + strlen(s);
        while (q > s && (q[-1] == ',' || q[-1] == ')' || q[-1] == ' ' || q[-1] == '\t'))
            q--;
        n = 0;
        while (q > s && q[-1] != ' ' && q[-1] != '\t')
            q--, n++;
        if (n == 0 || n >= sizeof name) {
            p++;
            continue;
        }
        memcpy(name, q, n);
        name[n] = 0;
        for (j = b; j < e && !used; j++)
            used = names(ptx.l[j], name);
        for (j = 0; j < cas.n; j++) {
            int oi;
            if (sscanf(skipws(cas.l[j]), "out %d", &oi) == 1 && oi == p)
                isout = 1;
        }
        if (used || isout) {
            p++;
            np++;
            continue;
        }
        /* drop it: the line (and a comma left dangling before a ')'), and its case.txt line; later indices - 1 */
        lcopy(&t, &ptx);
        free(t.l[i]);
        memmove(t.l + i, t.l + i + 1, (size_t)(t.n - i - 1) * sizeof(char *));
        t.n--;
        /* the parameter now last ends without a comma (and takes the ')' if the dropped one had it) */
        for (j = b - 2; j >= (ent < 0 ? 0 : ent); j--)
            if (strstr(t.l[j], ".param")) {
                char *ln = t.l[j], *nl2;
                size_t m = strlen(ln);
                while (m && (ln[m - 1] == ' ' || ln[m - 1] == '\t'))
                    m--;
                if (m && ln[m - 1] == ',')
                    m--;
                nl2 = (char *)xmalloc(m + 2);
                memcpy(nl2, ln, m);
                nl2[m] = 0;
                if (strchr(s, ')') && !strchr(nl2, ')'))
                    strcat(nl2, ")");
                free(t.l[j]);
                t.l[j] = nl2;
                break;
            }
        lfree(&tc);
        for (j = 0; j < cas.n; j++) {
            const char *c = skipws(cas.l[j]);
            char w[16], rest[512], ns[600];
            int k;
            if (sscanf(c, "%15s %d%511[^\n]", w, &k, rest) >= 2 &&
                (!strcmp(w, "buf") || !strcmp(w, "scalar") || !strcmp(w, "out"))) {
                if (sscanf(c, "%15s %d%511[^\n]", w, &k, rest) == 2)
                    rest[0] = 0;
                if (k == p)
                    continue;
                sprintf(ns, "%s %d%s", w, k > p ? k - 1 : k, rest);
                push(&tc, xstrdup(ns));
            } else
                push(&tc, xstrdup(cas.l[j]));
        }
        if (try_case(&t, &tc, sig_out > p ? sig_out - 1 : sig_out)) {
            changed = 1;
            if (verbose)
                fprintf(stderr, "pxreduce: parameter %d (%s) dropped\n", p, name);
            body_range(&ptx, &b, &e);
            i--; /* the same line (now empty) again: the next parameter keeps index p */
        } else {
            p++;
            np++;
        }
    }
    (void)np;
    /* .reg .t %x<N>: N the highest index the body names + 1 */
    for (i = b; i < e; i++) {
        const char *s = strstr(ptx.l[i], ".reg"), *pc, *lt;
        char pre[64], ns[256], *nl;
        int hi = -1, cnt;
        size_t n, at;
        if (!s || !(pc = strchr(s, '%')) || !(lt = strchr(pc, '<')) || (size_t)(lt - pc) >= sizeof pre ||
            sscanf(lt, "<%d>", &cnt) != 1)
            continue;
        n = (size_t)(lt - pc);
        memcpy(pre, pc, n);
        pre[n] = 0;
        for (j = b; j < e; j++) {
            const char *q;
            if (j == i)
                continue;
            for (q = strstr(ptx.l[j], pre); q; q = strstr(q + 1, pre))
                if (q[n] >= '0' && q[n] <= '9' && atoi(q + n) > hi)
                    hi = atoi(q + n);
        }
        if ((hi + 1 > 0 ? hi + 1 : 1) >= cnt)
            continue;
        at = (size_t)(lt - ptx.l[i]);
        if (at > 128)
            continue;
        memcpy(ns, ptx.l[i], at);
        sprintf(ns + at, "<%d>;", hi + 1 > 0 ? hi + 1 : 1);
        nl = xstrdup(ns);
        set_line(&t, i, nl);
        if (try_case(&t, &cas, sig_out))
            changed = 1;
    }
    lfree(&t);
    free(t.l);
    lfree(&tc);
    free(tc.l);
    return changed;
}

static int find_pred(const char *casedir, const char *argv0, const char *opt)
{
    const char *want = opt;
    int i;
    char *p, *slash;
    for (i = 0; !want && i < cas.n; i++) {
        const char *s = skipws(cas.l[i]);
        if (!strncmp(s, "predicate ", 10))
            want = skipws(s + 10);
    }
    if (!want)
        want = "pxdiff.sh";
    if (strchr(want, '/')) {
        pred = xstrdup(want);
        return access(pred, R_OK) == 0;
    }
    p = cat3(casedir, "/", want); /* beside the case */
    if (!access(p, R_OK)) {
        pred = p;
        return 1;
    }
    free(p);
    slash = strrchr(argv0, '/'); /* beside pxreduce (sass/) */
    if (slash) {
        char *d = xstrdup(argv0);
        d[slash - argv0] = 0;
        p = cat3(d, "/", want);
        free(d);
        if (!access(p, R_OK)) {
            pred = p;
            return 1;
        }
        free(p);
    }
    pred = xstrdup(want); /* on the PATH */
    return 1;
}

static int count_ins(void)
{
    int b, e, i, n = 0;
    body_range(&ptx, &b, &e);
    for (i = b; i < e; i++)
        n += is_ins(ptx.l[i]) && !is_label(ptx.l[i]);
    return n;
}

int main(int argc, char **argv)
{
    const char *casedir = 0, *opt = 0;
    char model[64];
    int i, r, out, round, n0;
    size_t n;
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            verbose = 1;
        else if (!strcmp(argv[i], "-K"))
            keep_launch = 1;
        else if (!strcmp(argv[i], "-t") && i + 1 < argc)
            tmo = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc)
            opt = argv[++i];
        else if (argv[i][0] != '-' && !casedir)
            casedir = argv[i];
        else {
            fprintf(stderr, "usage: pxreduce [-v] [-K] [-t SECONDS] [-p PREDICATE] CASEDIR\n");
            return 2;
        }
    if (!casedir) {
        fprintf(stderr, "usage: pxreduce [-v] [-K] [-t SECONDS] [-p PREDICATE] CASEDIR\n");
        return 2;
    }
    n = strlen(casedir);
    while (n > 1 && casedir[n - 1] == '/')
        n--;
    {
        char *c = xstrdup(casedir);
        c[n] = 0;
        casedir = c;
    }
    if (strchr(casedir, '\'')) {
        fprintf(stderr, "pxreduce: a quote in the path\n");
        return 2;
    }
    {
        char *p = cat3(casedir, "/", "k.ptx"), *c = cat3(casedir, "/", "case.txt");
        if (!readlines(p, &ptx) || !readlines(c, &cas)) {
            fprintf(stderr, "pxreduce: %s needs k.ptx and case.txt\n", casedir);
            return 2;
        }
        free(p);
        free(c);
    }
    find_pred(casedir, argv[0], opt);
    rg_decls(&ptx);
    rg_check = rg_ok(&ptx);
    if (verbose && !rg_check)
        fprintf(stderr, "pxreduce: the case reads a register before writing it: the check of that is off\n");
    nbar0 = count_bar(&ptx);
    dl_check = dl_ok(&ptx);
    if (verbose && !dl_check)
        fprintf(stderr, "pxreduce: the case has a load nothing uses: the check of that is off\n");
    if (strchr(pred, '\'')) {
        fprintf(stderr, "pxreduce: a quote in the predicate's path\n");
        return 2;
    }
    mind = cat3(casedir, ".min", "");
    tryd = cat3(casedir, ".min.try", "");
    copydir(casedir, mind);
    copydir(casedir, tryd);
    r = run_pred(mind, &out, model);
    if (r != 1) {
        fprintf(stderr, "pxreduce: the predicate (%s) exits %d on the case, not 1: nothing to reduce\n", pred, r);
        return 2;
    }
    has_sig = out >= 0;
    sig_out = out;
    sig_fault = pred_fault;
    strcpy(sig_model, model);
    n0 = count_ins();
    if (verbose)
        fprintf(stderr, "pxreduce: %d instructions, signature %s out %d %s\n", n0, has_sig ? "" : "(none)", out, model);
    for (round = 1;; round++) {
        int ch = 0;
        ch |= pass_ins();
        ch |= pass_blocks();
        ch |= pass_operands();
        ch |= pass_case();
        ch |= pass_params();
        if (verbose)
            fprintf(stderr, "pxreduce: round %d: %d instructions\n", round, count_ins());
        if (!ch)
            break;
    }
    /* the candidate directory: its files, then itself (by name) */
    {
        DIR *d = opendir(tryd);
        struct dirent *e;
        while (d && (e = readdir(d)) != 0)
            {
                char *p = cat3(tryd, "/", e->d_name);
                struct stat st;
                if (!stat(p, &st) && S_ISREG(st.st_mode))
                    remove(p);
                free(p);
            }
        if (d)
            closedir(d);
        rmdir(tryd);
    }
    printf("pxreduce: %d -> %d instructions, %ld tries, %ld kept: %s\n", n0, count_ins(), ntry, nkeep, mind);
    return 0;
}
