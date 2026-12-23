/* card.c: nvrm's made-up card (nvrm/tests/fakecard.c, in place of VFIO), for programs with mcuda's run time (cuda/hw), so
   that the way to a card without NVIDIA's kernel driver is tested by any program, without a card. nvrm starts it and gives
   it work as if it were one; it reads the launches (QMD, constant banks) and the copies by the page tables. What it has
   not is something that runs the GPU's code: a kernel's PTX, from which our own code was made, is run by the CPU's engine
   (cuda/ptxexec.c), where the card would run that code. So not tested are that code itself, and all that depends on time.
   The engine reaches the card's memory where the card has it (fake_mirror): an address that is mapped nowhere is a fault,
   as it is on a card; one that only the computer has is not. */
#include "../../../nvrm/tests/fakevfio.c" /* (in place of gsp_vfio.c) */
#include "../../ptx.h"
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
/* the engine's locks and threads, but each worker's job can end in a fault */
#define mcuda_par par
#include "../../lock.c"
#undef mcuda_par

extern void (*hw_see_kernel)(unsigned long long code, const char *name, const char *const *text, int ntext,
                             unsigned long long (*global)(void *module, const char *name), void *module);

static struct kern {
    struct kern *next;
    unsigned long long code;
    char *name, *text;
    McModule *m;
    McFunc *f;
    int bound;
} *kerns;
static pthread_mutex_t kerns_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long ran;

/* ---- faults ---- */
static __thread sigjmp_buf *out_of;
static volatile unsigned long long fault_at;
static volatile int faults;
static struct sigaction before[2];
static void on_fault(int sig, siginfo_t *i, void *u)
{
    struct sigaction *b = &before[sig == SIGBUS];
    if (out_of) {
        sigjmp_buf *j = out_of;
        out_of = 0;
        if (!faults++)
            fault_at = (unsigned long long)(size_t)i->si_addr;
        siglongjmp(*j, 1);
    }
    if (b->sa_flags & SA_SIGINFO)
        b->sa_sigaction(sig, i, u);
    else if (b->sa_handler != SIG_DFL && b->sa_handler != SIG_IGN)
        b->sa_handler(sig);
    else
        sigaction(sig, b, 0); /* (it happens again, and ends the program) */
}
struct guarded {
    void (*fn)(void *arg, int worker);
    void *arg;
};
static void guard(void *arg, int worker)
{
    struct guarded *g = (struct guarded *)arg;
    sigjmp_buf j;
    if (!sigsetjmp(j, 1)) {
        out_of = &j;
        g->fn(g->arg, worker);
    }
    out_of = 0;
}
void mcuda_par(int n, void (*fn)(void *arg, int worker), void *arg)
{
    struct guarded g;
    g.fn = fn, g.arg = arg;
    par(n, guard, &g);
}

/* ---- the kernels ---- */
/* the texts as one: the first one's .version, .target and .address_size are for all */
static char *join(const char *const *text, int n)
{
    size_t len = 1;
    int i;
    char *t, *o;
    for (i = 0; i < n; i++)
        len += strlen(text[i]) + 1;
    if (!(o = t = (char *)malloc(len)))
        return 0;
    for (i = 0; i < n; i++) {
        const char *s = text[i], *e;
        for (; *s; s = e) {
            e = strchr(s, '\n');
            e = e ? e + 1 : s + strlen(s);
            if (i && (!strncmp(s, ".version", 8) || !strncmp(s, ".target", 7) || !strncmp(s, ".address_size", 13)))
                continue;
            memcpy(o, s, (size_t)(e - s)), o += e - s;
        }
        *o++ = '\n';
    }
    *o = 0;
    return t;
}
static void see(unsigned long long code, const char *name, const char *const *text, int ntext,
                unsigned long long (*global)(void *module, const char *name), void *module)
{
    struct kern *k = (struct kern *)calloc(1, sizeof *k);
    Gvar *g;
    if (!k || !(k->text = join(text, ntext)) || !(k->name = strdup(name)))
        exit(2);
    k->code = code;
    if (!(k->m = mc_module_load(k->text, k->name)) || !(k->f = mc_module_func(k->m, name)))
        fprintf(stderr, "the made-up card: %s: %s\n", name, mc_error());
    /* its variables are the card's, with what the module's loading put there */
    for (g = k->m ? k->m->gvars : 0; g; g = g->next)
        if (g->space != SP_SHARED) {
            unsigned long long at = global(module, g->name);
            if (at)
                g->addr = (u8 *)(size_t)at, g->is_extern = 0;
        }
    pthread_mutex_lock(&kerns_mu);
    k->next = kerns, kerns = k;
    pthread_mutex_unlock(&kerns_mu);
}
static gsp_u32 run_one(struct fake *f, const struct fake_launch *l, gsp_u64 *at)
{
    struct kern *k;
    u64 st = 0, params = l->size - 0x380;
    int i, rc;
    pthread_mutex_lock(&kerns_mu);
    for (k = kerns; k && k->code != l->code; k = k->next) {}
    pthread_mutex_unlock(&kerns_mu);
    if (!k || !k->f) {
        fprintf(stderr, "the made-up card: no text of the program at 0x%llx\n", l->code);
        return *at = l->code, 13;
    }
    if (mc_func_param_bytes(k->f) > params) {
        printf("FAIL the made-up card: %s: %lu bytes of parameters, not %lu\n", k->name, params, mc_func_param_bytes(k->f));
        return 13;
    }
    mc_func_limits(k->f, 0, 0, &st); /* (shared memory: 0x400 bytes are the system's; the block number is in none of them) */
    st = (0x400 + st + 127) & ~127ul;
    if (l->shared < st) {
        printf("FAIL the made-up card: %s: %u bytes of shared memory, not %lu\n", k->name, l->shared, st);
        return 13;
    }
    fake_mirror(f), faults = 0, ran++;
    for (i = 0; i < 2; i++) { /* (the program may have set its own since) */
        struct sigaction sa, old;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault, sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(i ? SIGBUS : SIGSEGV, &sa, &old);
        if (!(old.sa_flags & SA_SIGINFO) || old.sa_sigaction != on_fault)
            before[i] = old;
    }
    rc = mc_launch_buf(k->f, l->grid, l->block, l->shared - st, (const char *)l->bank + 0x380);
    for (i = 0; i < 2; i++)
        sigaction(i ? SIGBUS : SIGSEGV, &before[i], 0);
    if (faults) {
        stripes_ready = 0; /* (a thread may have had one) */
        return *at = fault_at, 31;
    }
    return rc ? 13 : 0;
}

static gsp_u32 run(void *f, const struct fake_launch *l, gsp_u64 *at)
{
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER; /* (one card's memory is in this process, and one engine) */
    gsp_u32 e;
    pthread_mutex_lock(&one);
    e = run_one((struct fake *)f, l, at);
    pthread_mutex_unlock(&one);
    return e;
}

static void new_card(struct fake *f, int n)
{
    (void)n;
    if (getenv("GSPCARD_VRAM")) /* (MB) */
        fake_set(f, "vram", (unsigned)atoi(getenv("GSPCARD_VRAM")));
    fake_runner(f, run, f);
}
static void at_end(void)
{
    int i;
    /* (nvrm has stopped its cards by now, but it closes none at an exit) */
    for (i = 0; i < 4; i++) {
        struct fake *f = fakevfio_card[i];
        if (f)
            fakevfio_bad += fake_get(f, "bad") + (fake_get(f, "up") || fake_get(f, "master"));
    }
    if (getenv("GSPCARD_COUNT"))
        fprintf(stderr, "the made-up card: %lu launches run, %d complaints\n", ran, fakevfio_bad);
    if (fakevfio_bad) {
        fflush(stdout);
        _exit(77);
    }
}
__attribute__((constructor)) static void start_here(void)
{
    const char *n = getenv("GSPCARD_CARDS");
    if (n)
        fakevfio_count = atoi(n);
    fakevfio_new = new_card, hw_see_kernel = see;
    atexit(at_end); /* (before nvrm's own: it runs after that) */
}

/* (cuda/mux/mux.c's, for programs that ask: this is the GPU's run time) */
__attribute__((weak)) const char *mcuda_backend(void) { return "gpu"; }
