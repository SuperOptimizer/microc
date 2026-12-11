/* remark.c: performance remarks (remark.h). */
#include "remark.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int rm_mode = -1; /* 0 off, 1 standard error, 2 a file */
static int rm_tier = -1;  /* the highest tier made: 1 fallbacks (the default), 3 all */
static char rm_path[1024];

void perf_remark_tier(int tier)
{
    rm_tier = tier;
}

/* tier 1, fallback: the compiler took a slower path than it would have taken; nearly no noise. The rest: tier 3,
   advisory - a pattern in the code whose cost is not known. (Tier 2 is nwc's: these joined to measured times.) */
static int rm_tier_of(const char *category)
{
    static const char *const fallback[] = {"sass-refused", "sass-ra-retry", "sass-list-order-dropped",
                                           "sass-list-order-spills", "occupancy-mincta-dropped", "local-mem",
                                           "sass-stretch-order3", 0};
    int k;
    for (k = 0; category && fallback[k]; k++)
        if (!strcmp(category, fallback[k]))
            return 1;
    return 3;
}

/* the confidence of a remark: "standalone" for own SASS made by mcc alone (without the run time's device library and
   settings: PX_FAST), "pipeline" for the rest (what the program's own build and run make) */
static const char *rm_conf(const char *category)
{
    static const char *const sass[] = {"sass-", "occupancy-mincta", "occupancy-regs", "local-mem", 0};
    int k;
    if (!perf_remark_mcc())
        return "pipeline";
    for (k = 0; category && sass[k]; k++)
        if (!strncmp(category, sass[k], strlen(sass[k])))
            return "standalone";
    return "pipeline";
}

int perf_remark_all(void)
{
    if (!perf_remark_on())
        return 0;
    if (rm_tier < 0) {
        const char *t = getenv("MCC_PERF_TIER");
        rm_tier = t && (!strcmp(t, "all") || atoi(t) >= 3) ? 3 : 1;
    }
    return rm_tier >= 3;
}

void perf_remark_set(const char *dest, const char *output)
{
    if (!dest)
        dest = getenv("MCC_PERF_REMARKS");
    rm_mode = 0;
    if (!dest || !*dest || !strcmp(dest, "0"))
        return;
    rm_mode = 1;
    if (!strcmp(dest, "@")) {
        if (output && strlen(output) + 9 < sizeof rm_path) {
            sprintf(rm_path, "%s.remarks", output);
            rm_mode = 2;
        }
    } else if (dest[0] == '/' && strlen(dest) < sizeof rm_path) {
        strcpy(rm_path, dest);
        rm_mode = 2;
    }
}

int perf_remark_on(void)
{
    if (rm_mode < 0)
        perf_remark_set(0, 0);
    return rm_mode > 0;
}

/* each remark once a process: a table of the hashes of those made */
#define RM_SEEN 4096
static unsigned long rm_seen[RM_SEEN];

static int rm_first(const char *s)
{
    unsigned long h = 1469598103934665603UL;
    unsigned k, i;
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211UL;
    h |= 1;
    for (k = 0, i = (unsigned)(h % RM_SEEN); k < RM_SEEN; k++, i = (i + 1) % RM_SEEN) {
        if (rm_seen[i] == h)
            return 0;
        if (!rm_seen[i]) {
            rm_seen[i] = h;
            return 1;
        }
    }
    return 1;
}

static void rm_clean(char *s)
{
    for (; *s; s++)
        if (*s == '\t' || *s == '\n')
            *s = ' ';
}

void perf_remark(const char *fn, const char *category, double est, const char *loc, const char *fmt, ...)
{
    char text[1024], line[2048], e[32];
    va_list ap;
    int fd;
    size_t n;
    if (!perf_remark_on() || (rm_tier_of(category) > 1 && !perf_remark_all()))
        return;
    va_start(ap, fmt);
    if (strlen(fmt) > 400) {
        strcpy(text, "(remark text too long)");
    } else {
        /* (C89 has no vsnprintf: the callers' texts are short and their %s arguments cut with %.Ns) */
        vsprintf(text, fmt, ap);
    }
    va_end(ap);
    text[sizeof text - 1] = 0;
    rm_clean(text);
    if (est >= 0)
        sprintf(e, "%.3f", est);
    else
        strcpy(e, "-");
    sprintf(line, "%s%.300s\t%d\t%.60s\t%s\t%.300s\t%.1000s\t%s\n", rm_mode == 1 ? "mcc-perf\t" : "", fn ? fn : "-",
            rm_tier_of(category), category ? category : "-", e, loc && *loc ? loc : "-", text, rm_conf(category));
    if (!rm_first(line))
        return;
    n = strlen(line);
    if (rm_mode == 2 && (fd = open(rm_path, O_WRONLY | O_CREAT | O_APPEND, 0644)) >= 0) {
        if (write(fd, line, n) < 0)
            n = 0;
        close(fd);
    } else if (write(2, line, n) < 0) {
        n = 0;
    }
}
