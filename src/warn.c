/* Warnings that have a name: -W<name> turns one on, -Wno-<name> off, -Werror=<name> makes it an error, -Wall, -Wextra
   and -Wconversion turn on groups of them, -w silences every warning, and -Werror makes errors of those that are on. A
   name mcc does not know draws a warning of its own (a misspelt flag otherwise does nothing without a word); names
   that gcc or clang know and mcc does not implement are accepted as they are. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "mcc.h"

u8 wstate[W_COUNT]; /* 0 off, 1 a warning, 2 an error */
int opt_nowarn;     /* -w */
static u8 wset[W_COUNT]; /* set by its own flag: a group does not change it */
static u8 wgrp[W_COUNT]; /* turned on by a group (-Wall, -Wextra, -Wconversion) */
static int werror_all;

static const struct {
    const char *name;
    u8 on;  /* 1: on by default, 2: -Wall, 3: -Wextra, 4: -Wconversion */
} wtab[W_COUNT] = {
    {"unused-result", 1},
    {"return-type", 1},
    {"format", 1},
    {"array-bounds", 1},
    {"uninitialized", 2},
    {"sign-compare", 3},
    {"shorten-64-to-32", 4},
    {"float-conversion", 4},
    {"unknown-warning-option", 1},
};

/* the names of other compilers' warnings: accepted, and nothing done */
static const char *const known[] = {
    "NSObject-attribute abi abi-tag absolute-value address address-of-packed-member aggregate-return ",
    "aggressive-loop-optimizations aliasing align-commons aligned-new all alloc-size alloc-size-larger-than ",
    "alloc-zero alloca alloca-larger-than ampersand analyzer-allocation-size analyzer-deref-before-check ",
    "analyzer-double-fclose analyzer-double-free analyzer-exposure-through-output-file ",
    "analyzer-exposure-through-uninit-copy analyzer-fd-access-mode-mismatch analyzer-fd-double-close ",
    "analyzer-fd-leak analyzer-fd-phase-mismatch analyzer-fd-type-mismatch analyzer-fd-use-after-close ",
    "analyzer-fd-use-without-check analyzer-file-leak analyzer-free-of-non-heap analyzer-imprecise-fp-arithmetic ",
    "analyzer-infinite-loop analyzer-infinite-recursion analyzer-jump-through-null analyzer-malloc-leak ",
    "analyzer-mismatching-deallocation analyzer-null-argument analyzer-null-dereference analyzer-out-of-bounds ",
    "analyzer-overlapping-buffers analyzer-possible-null-argument analyzer-possible-null-dereference ",
    "analyzer-putenv-of-auto-var analyzer-shift-count-negative analyzer-shift-count-overflow ",
    "analyzer-stale-setjmp-buffer analyzer-symbol-too-complex analyzer-tainted-allocation-size ",
    "analyzer-tainted-array-index analyzer-tainted-assertion analyzer-tainted-divisor analyzer-tainted-offset ",
    "analyzer-tainted-size analyzer-too-complex analyzer-undefined-behavior-ptrdiff ",
    "analyzer-undefined-behavior-strtok analyzer-unsafe-call-within-signal-handler analyzer-use-after-free ",
    "analyzer-use-of-pointer-in-stale-stack-frame analyzer-use-of-uninitialized-value analyzer-va-arg-type-mismatch ",
    "analyzer-va-list-exhausted analyzer-va-list-leak analyzer-va-list-use-after-va-end analyzer-write-to-const ",
    "analyzer-write-to-string-literal arith-conversion array-bounds array-compare array-parameter array-temporaries ",
    "assign-intercept attribute-alias attribute-warning attributes bad-function-cast bidi-chars bool-compare ",
    "bool-operation builtin-declaration-mismatch builtin-macro-redefined c++-compat c++0x-compat c++11-compat ",
    "c++11-extensions c++14-compat c++14-extensions c++17-compat c++17-extensions c++1z-compat c++20-compat ",
    "c++20-extensions c++23-extensions c++26-extensions c++2a-compat c-binding-type c11-c23-compat c11-extensions ",
    "c23-c2y-compat c90-c99-compat c99-c11-compat c99-extensions calloc-transposed-args cannot-profile cast-align ",
    "cast-function-type cast-qual cast-result cast-user-defined catch-value changes-meaning char-subscripts ",
    "character-truncation chkp class-conversion class-memaccess clobbered comma comma-subscript comment comments ",
    "compare-distinct-pointer-types compare-reals complain-wrong-lang conditional-uninitialized ",
    "conditionally-supported constant-conversion conversion conversion-extra conversion-null ",
    "coverage-invalid-line-number coverage-mismatch coverage-too-many-conditions coverage-too-many-paths ",
    "covered-switch-default cpp ctad-maybe-unsupported ctor-dtor-privacy dangling-else dangling-pointer ",
    "dangling-reference date-time declaration-after-statement declaration-missing-parameter-type ",
    "defaulted-function-deleted delete-incomplete delete-non-virtual-dtor deprecated deprecated-copy ",
    "deprecated-copy-dtor deprecated-declarations deprecated-enum-enum-conversion deprecated-enum-float-conversion ",
    "deprecated-literal-operator deprecated-non-prototype deprecated-variadic-comma-omission designated-init ",
    "disabled-optimization discarded-array-qualifiers discarded-qualifiers div-by-zero do-subscript documentation ",
    "double-promotion duplicate-decl-specifier duplicated-branches duplicated-cond effc++ elaborated-enum-base ",
    "empty-body endif-labels enum-compare enum-conversion enum-int-mismatch error ",
    "error-implicit-function-declaration everything exceptions expansion-to-defined extensions ",
    "external-argument-mismatch extra extra-semi extra-semi-stmt fatal-errors flex-array-member-not-at-end ",
    "float-conversion float-equal format format-contains-nul format-diag format-extra-args format-nonliteral ",
    "format-overflow format-security format-signedness format-truncation format-y2k format-zero-length frame-address ",
    "frame-larger-than free-labels free-nonheap-object function-elimination global-module gnu hardened header-guard ",
    "hidden-declarations hsa if-not-aligned ignored-attributes ignored-qualifiers implicit implicit-fallthrough ",
    "implicit-float-conversion implicit-function-declaration implicit-int implicit-int-float-conversion ",
    "implicit-interface implicit-procedure inaccessible-base incompatible-pointer-types ",
    "incompatible-pointer-types-discards-qualifiers infinite-recursion inherited-variadic-ctor init-list-lifetime ",
    "init-self inline int-conversion int-in-bool-context int-to-pointer-cast integer-division interference-size ",
    "intrinsic-shadow intrinsics-std invalid-constexpr invalid-imported-macros invalid-memory-model invalid-offsetof ",
    "invalid-pch invalid-utf8 jump-misses-init larger-than larger-than- leading-whitespace line-truncation ",
    "literal-suffix logical-not-parentheses logical-op long-long lto-type-mismatch main maybe-musttail-local-addr ",
    "maybe-uninitialized memset-elt-size memset-transposed-args misleading-indentation mismatched-dealloc ",
    "mismatched-new-delete mismatched-special-enum mismatched-tags missing-attributes missing-braces ",
    "missing-declarations missing-field-initializers missing-format-attribute missing-include-dirs missing-noreturn ",
    "missing-parameter-name missing-parameter-type missing-profile missing-prototypes missing-requires ",
    "missing-template-keyword missing-variable-declarations multichar multiple-inheritance multistatement-macros ",
    "musttail-local-addr namespaces narrowing nested-externs newline-eof no-alloc-size-larger-than ",
    "no-alloca-larger-than no-frame-larger-than no-larger-than no-stack-usage no-vla-larger-than noexcept ",
    "noexcept-type non-template-friend non-virtual-dtor nonnull nonnull-compare normalized nrvo null-dereference ",
    "objc-root-class odr old-style-cast old-style-declaration old-style-definition openacc-parallelism openmp ",
    "openmp-simd overflow overlength-strings overloaded-virtual override-init override-init-side-effects ",
    "overwrite-recursive packed packed-bitfield-compat packed-not-aligned padded parentheses pedantic ",
    "pessimizing-move placement-new pmf-conversions pointer-arith pointer-compare pointer-sign pointer-to-int-cast ",
    "pragma-once-outside-header pragmas prio-ctor-dtor property-assign-default protocol psabi range-loop-construct ",
    "real-q-constant realloc-lhs realloc-lhs-all redundant-decls redundant-move redundant-tags register reorder ",
    "reserved-identifier restrict return-local-addr return-mismatch return-type scalar-storage-order scope selector ",
    "self-move sequence-point shadow shadow-compatible-local shadow-ivar shadow-local shift-count-negative ",
    "shift-count-overflow shift-negative-value shift-overflow shorten-64-to-32 sign-compare sign-conversion ",
    "sign-promo sized-deallocation sizeof-array-argument sizeof-array-div sizeof-pointer-div ",
    "sizeof-pointer-memaccess sometimes-uninitialized stack-protector stack-usage strict-aliasing strict-flex-arrays ",
    "strict-null-sentinel strict-overflow strict-prototypes strict-selector-match string-compare string-plus-int ",
    "stringop-overflow stringop-overread stringop-truncation subobject-linkage suggest-attribute ",
    "suggest-final-methods suggest-final-types suggest-override surprising switch switch-bool switch-default ",
    "switch-enum switch-outside-range switch-unreachable sync-nand synth system-headers tabs target-lifetime ",
    "tautological-compare template-body template-id-cdtor template-names-tu-local templates terminate traditional ",
    "traditional-conversion trailing-whitespace trampolines trigraphs trivial-auto-var-init tsan type-limits ",
    "undeclared-selector undef undefined-do-loop underflow unicode uninitialized unknown-pragmas ",
    "unknown-warning-option unreachable-code unreachable-code-break unsafe-loop-optimizations ",
    "unsuffixed-float-constants unterminated-string-initialization unused unused-but-set-parameter ",
    "unused-but-set-variable unused-command-line-argument unused-const-variable unused-dummy-argument ",
    "unused-function unused-label unused-local-typedefs unused-macros unused-parameter unused-result unused-value ",
    "unused-variable use-after-free use-without-only useless-cast varargs variadic-macros ",
    "vector-operation-performance vexing-parse virtual-inheritance virtual-move-assign vla vla-larger-than ",
    "vla-parameter voiding volatile volatile-register-var write-strings xor-used-as-pow ",
    "zero-as-null-pointer-constant zero-length-bounds zerotrip ",
    0};

void warn_init(void)
{
    int w;
    for (w = 0; w < W_COUNT; w++)
        if (!wset[w])
            wstate[w] = wtab[w].on == 1 || wgrp[w];
}

static void wgroup(int g)
{
    int w;
    for (w = 0; w < W_COUNT; w++)
        if (g == 4 ? wtab[w].on == 4 : wtab[w].on && wtab[w].on <= g)
            wgrp[w] = 1;
}

static int wfind(const char *n, size_t len)
{
    int w;
    for (w = 0; w < W_COUNT; w++)
        if (strlen(wtab[w].name) == len && memcmp(wtab[w].name, n, len) == 0)
            return w;
    if (len == 19 && memcmp(n, "maybe-uninitialized", len) == 0)
        return W_UNINIT;
    if (len == 22 && memcmp(n, "sometimes-uninitialized", len) == 0)
        return W_UNINIT;
    if (len == 14 && memcmp(n, "nodiscard", len) == 0)
        return W_UNUSED_RESULT;
    return -1;
}

static int wknown(const char *n, size_t len)
{
    static const char *const pre[] = {"gnu-", "c99-", "c11-", "c2x-", "c23-", "pre-c", "clang", "objc", "unused-",
                                      "deprecated", "tautological-", "thread-safety", "nullab", "unsafe-buffer",
                                      "microsoft", "documentation", "reserved-", "implicit-", "format-", "unknown-", 0};
    int k;
    for (k = 0; pre[k]; k++)
        if (strncmp(n, pre[k], strlen(pre[k])) == 0)
            return 1;
    for (k = 0; known[k]; k++) {
        const char *p = known[k];
        while (*p) {
            const char *e = strchr(p, ' ');
            if ((size_t)(e - p) == len && memcmp(p, n, len) == 0)
                return 1;
            p = e + 1;
        }
    }
    return 0;
}

/* A -W flag: 1 if it is one (and dealt with), 0 if not (-Wl, -Wa, -Wp are not). */
int warn_option(const char *a)
{
    const char *n;
    size_t len;
    int w, no = 0, err = 0, noerr = 0;
    if (strcmp(a, "-w") == 0) {
        opt_nowarn = 1;
        return 1;
    }
    if (a[0] != '-' || a[1] != 'W' || (a[2] && a[3] == ',' && (a[2] == 'l' || a[2] == 'a' || a[2] == 'p')))
        return 0;
    n = a + 2;
    if (strcmp(n, "error") == 0) {
        werror_all = 1;
        return 1;
    }
    if (strcmp(n, "no-error") == 0) {
        werror_all = 0;
        return 1;
    }
    if (strcmp(n, "all") == 0 || strcmp(n, "extra") == 0 || strcmp(n, "conversion") == 0) {
        wgroup(n[0] == 'a' ? 2 : n[0] == 'e' ? 3 : 4);
        return 1;
    }
    if (strncmp(n, "no-error=", 9) == 0)
        n += 9, noerr = 1;
    else if (strncmp(n, "error=", 6) == 0)
        n += 6, err = 1;
    else if (strncmp(n, "no-", 3) == 0)
        n += 3, no = 1;
    len = strcspn(n, "=");
    if (len == 10 && memcmp(n, "conversion", 10) == 0) {
        int k;
        for (k = W_SHORTEN; k <= W_FLOAT_CONV; k++) {
            wset[k] = 1;
            wstate[k] = no ? 0 : err ? 2 : noerr ? (wstate[k] ? 1 : 0) : 1;
        }
        return 1;
    }
    w = wfind(n, len);
    if (w < 0) {
        if (!no && !noerr && !wknown(n, len) && !opt_nowarn && !wset[W_UNKNOWN_OPT])
            fprintf(stderr, "mcc: warning: unknown warning option '%s' [-Wunknown-warning-option]\n", a);
        return 1;
    }
    wset[w] = 1;
    if (no)
        wstate[w] = 0;
    else if (err)
        wstate[w] = 2;
    else if (noerr)
        wstate[w] = wstate[w] ? 1 : 0;
    else
        wstate[w] = (u8)(n[len] == '=' && n[len + 1] == '0' ? 0 : 1); /* -Wformat=0 */
    return 1;
}

int warn_on(int w)
{
    return !opt_nowarn && wstate[w];
}

/* A named warning at loc, if it is on and loc is not in a system header (as gcc and clang: those are not the user's to fix). */
void warnw(int w, u32 loc, const char *fmt, ...)
{
    va_list ap;
    char f[512];
    int err;
    static u64 seen[4096]; /* (once for each place: a loop unrolled as it is read reads its body again) */
    static u32 nseen;
    u64 key = ((u64)(w + 1) << 32) | loc;
    u32 h;
    if (!warn_on(w) || (loc && pp_in_system(loc)))
        return;
    if (nseen < 3000) {
        for (h = ((loc ^ (u32)w << 27) * 2654435761u) >> 20; seen[h]; h = (h + 1) & 4095)
            if (seen[h] == key)
                return;
        seen[h] = key;
        nseen++;
    }
    err = wstate[w] == 2 || werror_all;
    if (strlen(fmt) + strlen(wtab[w].name) + 16 > sizeof f)
        fmt = "(a message too long)";
    strcpy(f, fmt);
    strcat(f, err ? " [-Werror=" : " [-W");
    strcat(f, wtab[w].name);
    strcat(f, "]");
    va_start(ap, fmt);
    vdiag(loc, err, f, ap);
    va_end(ap);
}
