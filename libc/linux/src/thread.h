/* Threads inside the Linux library: what sys.c (always linked) and pthread.c share. */
#ifndef MCC_THREAD_H
#define MCC_THREAD_H
#include <stddef.h>

#define TSD_KEYS 128

/* One per thread. A made thread has it in the mapping that holds its stack:
       guard | stack ... | this | 16 bytes the thread pointer points at | the thread's copy of the TLS image */
struct __pthread {
    volatile int tid;   /* set by clone, cleared (and its waiters woken) by the kernel when the thread is gone */
    volatile int state; /* T_JOINABLE, T_DETACHED, T_EXITED */
    void *result;
    void *(*fn)(void *);
    void *arg;
    char *map; /* 0 for the first thread */
    size_t map_size, guard, stack_size;
    void *tsd[TSD_KEYS];
    unsigned tsd_gen[TSD_KEYS];
    struct __pthread *next, *prev; /* every thread that has not ended (x86-64), under __thread_list_lock */
    char *fs;                      /* its thread pointer */
};
enum { T_JOINABLE, T_DETACHED, T_EXITED };

/* The image every thread gets a copy of, from the PT_TLS header. */
struct __tls_image {
    const char *data;
    size_t filesz, memsz, align;
    size_t bias; /* from the thread pointer to the copy */
};
extern struct __tls_image __tls;

#ifdef __x86_64__
/* x86-64: %fs points at these bytes, and the thread's copies of the thread-local images end there. Word 0 holds
   its own address (the ABI), word 1 the thread's table of blocks for objects loaded later (below); the rest is
   room where code built for the GNU C library reads its own things (%fs:0x28, %fs:0x30). */
#define __TCB_SIZE 64
/* The objects that have thread-local storage, by module number from 1 (1 is the program itself). One that was
   there when the program started, or found room later, has its block in every thread at a fixed distance below
   the thread pointer (off); any other gets a block in a thread when that thread first asks (__tls_get_addr). */
struct __tls_mod {
    const char *image;
    size_t filesz, memsz, align;
    size_t off; /* the block starts this far below the thread pointer; 0: made on demand */
    int dead;   /* its object was unloaded */
};
extern struct __tls_mod *__tls_mods;
extern size_t __tls_nmods;
size_t __tls_add(const char *image, size_t filesz, size_t memsz, size_t align, int fixed); /* its module number; 0: no room */
void __tls_freeze(size_t surplus); /* the size every thread's area has from now on */
void __tls_thread_exit(void);      /* gives back the blocks a thread got on demand */
void *__tls_get_addr(size_t *module_and_offset);
char *__tls_tp(void);              /* the thread pointer (%fs:0) */
#endif
char *__tls_main_area(void);
void __tls_main_enter(char *tp);
void __tls_main(void);             /* the first thread's area, and the thread pointer set to it */
extern unsigned long *__auxv;      /* what the kernel passed beside the environment */
extern int __libc_secure;          /* the program runs with rights its user has not: the environment is not trusted */
extern int __libc_dynamic;         /* the loader (dl.c) started this program: thread-local storage and initialisers are done */
extern void (*__exit_hook)(void);  /* called by exit after the atexit functions (the loader: destructors) */

extern struct __pthread *__thread_list; /* the first thread, and the others behind it */
extern volatile int __thread_list_lock;
extern int __libc_threaded; /* a second thread has been made */
struct __pthread *__thread_self(void);
void __thread_enter(struct __pthread *td); /* first thing a new thread does */
#ifdef __mcc_windows__
void __thread_leave(struct __pthread *td); /* last thing of a thread not made by pthread_create (windll.c) */
#endif
void __tls_fill(char *tp);                 /* a fresh copy of the image at thread pointer tp */

long __syscall(long number, long a, long b, long c, long d, long e, long f);
#ifdef __x86_64__
/* The sources name system calls by their aarch64 numbers; this turns each into the x86-64 one. */
#include "../sys/x86_64/sysnum.h"
#define __syscall(n, a, b, c, d, e, f) __syscall(__X64_SYS_##n, a, b, c, d, e, f)
#endif
void __set_tp(void *tp);
long __clone(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *tls, int *ctid);
void __unmap_exit(void *map, size_t size); /* unmaps (the caller's stack) and ends the thread */

/* locks of the library itself */
void __lock(volatile int *l);
void __unlock(volatile int *l);
int __trylock(volatile int *l);
long __futex_wait(volatile int *addr, int val, const void *timeout);
long __futex_wake(volatile int *addr, int n);

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE 128
#endif
