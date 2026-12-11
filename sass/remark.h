/* remark.h: performance remarks - where the compiler took a slower path, and what in the source would give it the
   faster one. Made by mcc (src/sx_remark.c: -Rperf, -fperf-remarks[=DEST]) and by the CUDA run time's own SASS
   (cuda/hw/sx_remark.c), both from sass/remark.c. Off unless asked for, and then nothing but a test of a flag.

   Where they go: MCC_PERF_REMARKS (or the option) = 1 / stderr: standard error, each line after "mcc-perf<TAB>";
   an absolute path: appended to that file; @: OUTPUT.remarks beside mcc's -o file (standard error where there is
   none, as in the run time). One line a remark, written with one write (O_APPEND): processes may share a file.

       function<TAB>category<TAB>est<TAB>file:line:col<TAB>what happened; fix: what to change

   function: the kernel's (or host function's) symbol; category: a fixed word (perf_remark's callers); est: the
   estimated fraction of the function's time lost, or "-"; the location "-" where none is known. A remark that
   was made once already (same function, category and text) is not made again by the same process. */
#ifndef SASS_REMARK_H
#define SASS_REMARK_H

int perf_remark_on(void); /* 0: off - test it before working anything out for a remark */
void perf_remark(const char *fn, const char *category, double est, const char *loc, const char *fmt, ...);
void perf_remark_set(const char *dest, const char *output); /* mcc: the option's DEST (0: the environment's), -o file */

#endif
