/* mcudahw: the driver, opened at run time; the devices' primary contexts; the per-thread state. */
#include "hw.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct HwDriver hw;
int hw_ndev;
CUdevice hw_devs[HW_MAXDEV];
CUhandle hw_ctxs[HW_MAXDEV];

typedef struct {
    int current; /* 1 + the device whose context was made this thread's, 0: none yet */
    int dev;     /* the thread's device (cudaSetDevice) */
    int err;     /* the last error */
} Tls;

static pthread_key_t key;
static pthread_once_t key_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mod_lock = PTHREAD_MUTEX_INITIALIZER;
static int state; /* 0: not tried, 1: open, 2: failed with init_err */
static int init_err;

static void key_make(void) { pthread_key_create(&key, free); }

static Tls *tls(void)
{
    Tls *t;
    pthread_once(&key_once, key_make);
    t = (Tls *)pthread_getspecific(key);
    if (!t) {
        t = (Tls *)calloc(1, sizeof *t);
        pthread_setspecific(key, t);
    }
    return t;
}

void hw_err_set(int e)
{
    static int verbose = -1;
    Tls *t = tls();
    if (t)
        t->err = e;
    if (verbose < 0) {
        const char *v = getenv("MCUDA_VERBOSE");
        verbose = v && v[0] && v[0] != '0';
    }
    if (verbose && e)
        fprintf(stderr, "mcuda: error %d\n", e);
}

int hw_err_get(int clear)
{
    Tls *t = tls();
    int e = t ? t->err : 0;
    if (t && clear)
        t->err = 0;
    return e;
}

void hw_lock(void) { pthread_mutex_lock(&mod_lock); }
void hw_unlock(void) { pthread_mutex_unlock(&mod_lock); }

void *hw_entry(const char *name) { return hw.lib ? dlsym(hw.lib, name) : 0; }

#define HW_NAME(m, name, args) name,
static const char *const names[] = {HW_DRIVER(HW_NAME) 0};

/* Why the driver could not be used, when that is a failure and not an absence: it is there and does not
   load, or loads and does not start. "" when it was opened, or is not on this machine, or finds no device. */
static char why[600];
const char *hw_why(void) { return why; }

int hw_amd_open(void);
const char *hw_amd_why(void);
static int open_driver(void)
{
    void *lib, **slot = (void **)(void *)&hw;
    const char *path = getenv("MCUDA_LIBCUDA"), *name, *msg;
    int i, n, r;
    size_t ml, nl;
    name = path && path[0] ? path : "libcuda.so.1";
    {
        /* MCUDA_DRY=1 MCUDA_DRY_AS=FILE: a dry run for the GPU FILE describes (dry.c) - no driver opened */
        const char *dry = getenv("MCUDA_DRY"), *as = getenv("MCUDA_DRY_AS");
        if (dry && dry[0] && dry[0] != '0' && as && as[0]) {
            int hw_dry_as(struct HwDriver *, const char *, char *);
            if (hw_dry_as(&hw, as, why))
                return 35;
            goto opened;
        }
    }
    {
        /* The driver: nvrm (NVIDIA's kernel driver directly, nv.c; our own code for the kernels) by default, libcuda
           (NVIDIA's user-space driver) as the fallback. MCUDA_DRIVER=nvrm|libcuda chooses; without it, the first word of
           $MCUDA_DRIVER_FILE (default ~/.config/mcuda/driver), where a machine whose GPUs are shared keeps "libcuda"
           (nvrm has run alone on its GPU, or beside processes of its own); else nvrm where it knows the kernel driver,
           libcuda where it does not or cannot open the GPU */
        const char *drv = getenv("MCUDA_DRIVER");
        int nvrm_driver_ok(char *, int), dflt = 0;
        char nw[200], conf[32] = "";
        if (!drv || !drv[0]) {
            const char *f = getenv("MCUDA_DRIVER_FILE"), *home = getenv("HOME");
            char path[600];
            FILE *cf;
            if (!f && home && strlen(home) < 500)
                snprintf(path, sizeof path, "%s/.config/mcuda/driver", home), f = path;
            if (f && (cf = fopen(f, "r"))) {
                if (fscanf(cf, "%31s", conf) != 1)
                    conf[0] = 0;
                fclose(cf);
            }
            drv = conf[0] ? conf : "nvrm";
            dflt = !conf[0];
            {
                /* (NVIDIA's assembler asked for - MCUDA_SASS ptxas/driver, or auto's per-kernel choice among it - is
                   libcuda's: under nvrm the gate's ref suite, NWC_SASS=ptxas, failed 109 of 158 tests in 24 s) */
                const char *ms = getenv("MCUDA_SASS");
                if (dflt && ms && (!strcmp(ms, "ptxas") || !strcmp(ms, "driver") || !strcmp(ms, "auto")))
                    drv = "libcuda";
            }
            if (dflt && !nvrm_driver_ok(nw, sizeof nw))
                drv = "libcuda"; /* (not asked for: quietly) */
        }
#ifdef __mcc_windows__
        /* (NVIDIA's Linux kernel driver, nvrm's, is not there on Windows: nvcuda.dll, and our own code for the kernels all the same) */
        setenv("MCUDA_SASS", "own", 0);
#endif
        if (drv && !strcmp(drv, "nvrm") && !nvrm_driver_ok(nw, sizeof nw)) {
            /* a kernel driver whose RM interface nvrm does not know (nvrm/nvrm.c: 580 to 621): libcuda, said once */
            fprintf(stderr, "mcuda: MCUDA_DRIVER=nvrm: %s; libcuda instead (NVRM_ANY_DRIVER=1: nvrm anyway)\n", nw);
            setenv("MCUDA_DRIVER", "libcuda", 1);
        } else if (drv && !strcmp(drv, "nvrm")) {
            int hw_nvrm_fill(struct HwDriver *);
            const int had_sass = getenv("MCUDA_SASS") != 0;
            setenv("MCUDA_SASS", "own", 0);
            if (hw_nvrm_fill(&hw)) {
                if (!dflt)
                    return 100;
                /* (the default, not asked for: the GPU would not open under nvrm - libcuda, said once) */
                fprintf(stderr, "mcuda: nvrm cannot open the GPU; libcuda instead (MCUDA_DRIVER=nvrm: nvrm or nothing)\n");
                setenv("MCUDA_DRIVER", "libcuda", 1);
                if (!had_sass)
                    unsetenv("MCUDA_SASS");
                memset(&hw, 0, sizeof hw);
                goto libcuda;
            }
            hw.lib = 0;
            goto opened;
        } else if (drv && drv[0] && strcmp(drv, "libcuda")) {
            snprintf(why, sizeof why, "MCUDA_DRIVER=%s: it is nvrm or libcuda", drv);
            return 35;
        }
    }
libcuda:
    /* The driver's own cache of compiled programs holds the kernels that are loaded whole (mod.c, job_whole: most):
       beside mcuda's where MCUDA_CACHE names one, and as large as the driver lets it be (its 1 GiB is less than
       ufsm's kernels take; what does not fit is compiled again by every process). The user's own settings stay. */
    {
        const char *mc = getenv("MCUDA_CACHE");
        char dir[900];
        if (mc && mc[0] && strlen(mc) < 800 && !getenv("CUDA_CACHE_PATH")) {
            sprintf(dir, "%s/driver", mc);
            setenv("CUDA_CACHE_PATH", dir, 0);
        }
        setenv("CUDA_CACHE_MAXSIZE", "4294967296", 0);
    }
    /* an AMD GPU, through our own (amd.c): asked for, or when there is no NVIDIA driver and the KFD is there */
    {
        const char *be = getenv("MCUDA_BACKEND");
        if (be && !strcmp(be, "amd")) {
            hw_amd_open();
            goto start;
        }
    }
    lib = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
    if (!lib && access("/dev/kfd", R_OK | W_OK) == 0 && !(path && path[0])) {
        hw_amd_open();
        r = hw.Init(0);
        if (r)
            return r == 100 ? 100 : r;
        goto counted;
    }
    if (!lib) {
        /* no such library ("...: libcuda.so.1", "libcuda.so.1: cannot open shared object file..."): absent */
        msg = dlerror();
        if (!msg)
            msg = "";
        ml = strlen(msg);
        nl = strlen(name);
        if (!((strncmp(msg, "no such shared object", 21) == 0 && ml >= nl && strcmp(msg + ml - nl, name) == 0) ||
              (strncmp(msg, name, nl) == 0 && strstr(msg, "cannot open shared object file"))))
            snprintf(why, sizeof why, "the driver (%s) is here but cannot be loaded: %s", name, msg);
        return 35; /* cudaErrorInsufficientDriver */
    }
    for (i = 0; names[i]; i++) {
        void *f = dlsym(lib, names[i]);
        size_t k = strlen(names[i]);
        if (!f && k > 3 && k < 64 && !strcmp(names[i] + k - 3, "_v2")) {
            /* (an older driver: cuEventElapsedTime_v2 came with 12.8, cuEventElapsedTime is the same call) */
            char nm[64];
            memcpy(nm, names[i], k - 3);
            nm[k - 3] = 0;
            f = dlsym(lib, nm);
        }
        if (!f) {
            snprintf(why, sizeof why, "the driver (%s) has no %s", name, names[i]);
            return 35;
        }
        slot[i] = f; /* (the members are all pointers to functions, in the order of the names) */
    }
    hw.lib = lib;
start:
opened:
    r = hw.Init(0);
    if (r) {
        if (!hw.lib && r == 100 && hw_amd_why()[0])
            snprintf(why, sizeof why, "no AMD GPU: %s", hw_amd_why());
        else if (r != 100)
            snprintf(why, sizeof why, "the driver (%s) does not start: cuInit gives error %d", name, r);
        return r == 100 ? 100 : r == 999 ? 999 : r;
    }
counted:
    n = 0;
    r = hw.DeviceGetCount(&n);
    if (r || n < 1)
        return 100; /* cudaErrorNoDevice */
    hw_ndev = n > HW_MAXDEV ? HW_MAXDEV : n;
    for (i = 0; !r && i < hw_ndev; i++)
        r = hw.DeviceGet(&hw_devs[i], i);
    {
        /* MCUDA_DRY=1: a dry run (dry.c) - the devices as the driver tells them, nothing done on them */
        const char *dry = getenv("MCUDA_DRY");
        if (!r && dry && dry[0] && dry[0] != '0') {
            void hw_dry_fill(struct HwDriver *);
            void hw_dry_total(size_t);
            void hw_dry_save(const struct HwDriver *, const char *, int, CUdevice);
            size_t t = 0;
            if (getenv("MCUDA_DRY_SAVE") && getenv("MCUDA_DRY_SAVE")[0])
                hw_dry_save(&hw, getenv("MCUDA_DRY_SAVE"), hw_ndev, hw_devs[0]);
            hw.DeviceTotalMem(&t, hw_devs[0]);
            hw_dry_total(t);
            hw_dry_fill(&hw);
        }
    }
    /* (no context here: hw_ctx_of makes the device's when it is first entered. Retaining device 0's primary context
       here made one in every process that only opened the driver - nwc's own-SASS precompile workers, which need
       none: 80 ms of system time, 150 MB and GPU memory each, and with 30 of them the driver's locks made it 50 s) */
    return r;
}

static int opened(void)
{
    if (state != 1) {
        pthread_mutex_lock(&init_lock);
        if (state == 0) {
            init_err = open_driver();
            state = init_err ? 2 : 1;
        }
        pthread_mutex_unlock(&init_lock);
        if (state != 1)
            return init_err;
    }
    return 0;
}

/* the driver opened and its devices known, no context made (what our own code generator needs) */
int hw_open(void) { return opened(); }

int hw_cur(void)
{
    Tls *t = tls();
    return t ? t->dev : 0;
}

CUhandle hw_ctx_of(int d)
{
    CUhandle c;
    if (opened() || d < 0 || d >= hw_ndev)
        return 0;
    pthread_mutex_lock(&init_lock);
    if (!hw_ctxs[d] && hw.PrimaryCtxRetain(&c, hw_devs[d]) == 0)
        hw_ctxs[d] = c;
    c = hw_ctxs[d];
    pthread_mutex_unlock(&init_lock);
    return c;
}

int hw_set_device(int d)
{
    Tls *t = tls();
    int r = opened();
    if (r)
        return r;
    if (d < 0 || d >= hw_ndev)
        return 101; /* cudaErrorInvalidDevice */
    if (!hw_ctx_of(d))
        return 101;
    if (t) {
        t->dev = d;
        t->current = 0; /* (hw_enter makes it current) */
    }
    return hw_enter();
}

int hw_enter(void)
{
    Tls *t = tls();
    int r, d = t ? t->dev : 0;
    if (t && t->current == d + 1)
        return 0;
    r = opened();
    if (r)
        return r;
    if (!hw_ctxs[d] && !hw_ctx_of(d))
        return 101;
    r = hw.CtxSetCurrent(hw_ctxs[d]);
    if (!r && t)
        t->current = d + 1;
    if (!r) {
        static int asked;
        const char *v = getenv("MCUDA_PRECOMPILE");
        if (v && v[0] && v[0] != '0' && !__sync_lock_test_and_set(&asked, 1))
            hw_precompile(atoi(v) > 0 ? atoi(v) : 1); /* (does not come back) */
    }
    return r;
}
