/* px_super.h - a superoptimiser over our own SASS for one kernel (px_super.c, docs/sass-superopt.md).
 *
 * The search runs where the kernel runs: the caller times each candidate cubin on the device with the
 * kernel's own arguments and checks its results (mcuda's MCUDA_SASS=auto / super, cuda/hw/mod.c). */
#ifndef PX_SUPER_H
#define PX_SUPER_H

#include <stddef.h>

/* Times the cubin img: 0 and *us (the least of some launches), 1 its results differ from the reference, 2 it
   could not be loaded or run (nothing more should be tried: the device may be gone). The first cubin the
   search times is the baseline (our own code as px_cubin makes it): the reference the others are checked
   against. */
typedef int (*px_super_timer)(void *ctx, const unsigned char *img, size_t len, double *us);

struct px_super_opt {
    double secs;     /* time for the static search (the annealing), all chains together */
    int chains;      /* independent annealing runs, each one candidate */
    int knobs;       /* 0: no search over px's switches */
    int ctl;         /* 0: no control-bit variants (reuse flags, yield) */
    unsigned seed;
    int verbose;     /* lines to stderr */
};

struct px_super_res {
    unsigned char *img; /* the fastest cubin (malloc), 0 if the baseline is it */
    size_t len;
    double base_us, best_us; /* our own code as it is, and the best found (the same if none is faster) */
    int tried, wrong;        /* candidates timed, and of them with wrong results */
    char label[200];         /* how the best was made */
};

/* Searches the code of kernel kname of the PTX texts. 0, or -1 with why (256 bytes): our code cannot be made
   (then nothing was timed), or 2 from the timer. */
int px_super(const char *const *text, int ntext, const char *kname, const struct px_super_opt *o, px_super_timer timer,
             void *ctx, struct px_super_res *res, char *why);

/* The static part alone, for tests and pxtool: the code px_compile makes for kname, reordered by the annealing
   for secs; *before / *after the cost model's cycles. The cubin of the reordered code in *img (malloc). */
int px_super_static(const char *const *text, int ntext, const char *kname, double secs, unsigned seed, double *before,
                    double *after, unsigned char **img, size_t *len, char *why);

#endif
