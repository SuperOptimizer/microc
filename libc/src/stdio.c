#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lock.h"

int __rename(const char *from, const char *to);
int __getpid(void);
typedef void (*OutFn)(void *ctx, const char *s, size_t n);
int __vformat(OutFn fn, void *ctx, const char *fmt, va_list ap);

#define F_READ 1
#define F_WRITE 2
#define F_EOF 4
#define F_ERR 8
#define F_LINE 16  /* flush at each newline */
#define F_UNBUF 32
#define F_OWNBUF 64 /* buffer was allocated by us */
#define F_READING 128 /* buffer holds input */
#define F_WRITING 256 /* buffer holds pending output */
#define F_APPEND 512
#define F_OPEN 1024

struct __file {
    int fd;
    int flags;
    char *buf;
    size_t cap;
    size_t pos; /* next byte to read, or number of bytes pending output */
    size_t len; /* bytes of input in the buffer */
    int unget;  /* pushed-back character or -1 */
    char small[1];
    int child;  /* popen: the child's process */
    /* called after each flush and at the close (closing = 1, the last call): fmemopen's and open_memstream's
       copies out of their memory file (libc/linux/src/ext.c) */
    void (*sync)(FILE *f, void *ctx, int closing);
    void *sync_ctx;
    struct __file *prev, *next; /* the streams opened (not the three standard ones), for fflush(NULL) */
#ifdef __MCC_THREADS
    struct __rlock lk;
#endif
};

/* stdin, stdout and stderr are static; every other stream is allocated when it is opened and freed when it is
   closed, as many as the descriptors allow - a table of FOPEN_MAX (64) streams let the 62nd fopen fail
   (ufsm's surfcomp keeps one stream per wrap). */
static struct __file files[3] = {
    { .fd = 0, .flags = F_READ | F_OPEN, .unget = -1 },
    { .fd = 1, .flags = F_WRITE | F_OPEN, .unget = -1 },
    { .fd = 2, .flags = F_WRITE | F_UNBUF | F_OPEN, .unget = -1 }
};
static struct __file *opened; /* the list of the others */
static int std_ready;

/* With threads, every stream has a lock that the functions below hold from
   start to finish, so that the output of one call stays in one piece; a
   thread may take the lock of a stream again while it holds it. */
#ifdef __MCC_THREADS
LOCK_DECL(table_lock);
#define FLOCK(f) RLOCK((f)->lk)
#define FUNLOCK(f) RUNLOCK((f)->lk)
#else
#define FLOCK(f) ((void)0)
#define FUNLOCK(f) ((void)0)
#endif

/* A new stream, marked as taken, on the list. */
static FILE *new_stream(void)
{
    FILE *f = (FILE *)calloc(1, sizeof *f);
    if (!f) {
        errno = ENOMEM;
        return 0;
    }
    f->flags = F_OPEN;
    f->unget = -1;
    LOCK(table_lock);
    f->next = opened;
    if (opened)
        opened->prev = f;
    opened = f;
    UNLOCK(table_lock);
    return f;
}

/* (off the list and freed; a standard stream stays) */
static void free_stream(FILE *f)
{
    if (f >= files && f < files + 3)
        return;
    LOCK(table_lock);
    if (f->prev)
        f->prev->next = f->next;
    else
        opened = f->next;
    if (f->next)
        f->next->prev = f->prev;
    UNLOCK(table_lock);
    free(f);
}

FILE *__stdin = &files[0];
FILE *__stdout = &files[1];
FILE *__stderr = &files[2];

static void prepare(FILE *f)
{
    if (f->buf)
        return;
    if (f == __stdout && !std_ready) {
        std_ready = 1;
        if (isatty(1))
            f->flags |= F_LINE;
    }
    if (!(f->flags & F_UNBUF)) {
        f->buf = malloc(BUFSIZ);
        if (f->buf) {
            f->cap = BUFSIZ;
            f->flags |= F_OWNBUF;
            return;
        }
    }
    f->buf = f->small;
    f->cap = 1;
}

static int flush_out(FILE *f)
{
    size_t done = 0;
    if (!(f->flags & F_WRITING))
        return 0;
    while (done < f->pos) {
        long n = write(f->fd, f->buf + done, f->pos - done);
        if (n <= 0) {
            f->flags |= F_ERR;
            f->pos = 0;
            return EOF;
        }
        done += (size_t)n;
    }
    f->pos = 0;
    f->flags &= ~F_WRITING;
    return 0;
}

/* Drops buffered input, moving the file position back to the logical one. */
static void drop_in(FILE *f)
{
    if (f->flags & F_READING) {
        long back = (long)(f->len - f->pos) + (f->unget >= 0);
        if (back)
            lseek(f->fd, -back, SEEK_CUR);
        f->pos = f->len = 0;
        f->flags &= ~F_READING;
    }
    f->unget = -1;
}

/* set by open_memstream and fmemopen: called when a stream has been flushed (closing: and is about to be closed) */
void __stdio_set_sync(FILE *f, void (*fn)(FILE *f, void *ctx, int closing), void *ctx)
{
    f->sync = fn;
    f->sync_ctx = ctx;
}

int fflush(FILE *f)
{
    int i, r = 0;
    if (f) {
        FLOCK(f);
        r = flush_out(f);
        if (f->sync)
            f->sync(f, f->sync_ctx, 0);
        FUNLOCK(f);
        return r;
    }
    for (i = 0; i < 3; i++)
        if (files[i].flags & F_OPEN) {
            FLOCK(&files[i]);
            r |= flush_out(&files[i]);
            if (files[i].sync) /* (fmemopen's and open_memstream's buffers too) */
                files[i].sync(&files[i], files[i].sync_ctx, 0);
            FUNLOCK(&files[i]);
        }
    {
        FILE *g;
        LOCK(table_lock);
        for (g = opened; g; g = g->next)
            if (g->flags & F_OPEN) {
                FLOCK(g);
                r |= flush_out(g);
                if (g->sync)
                    g->sync(g, g->sync_ctx, 0);
                FUNLOCK(g);
            }
        UNLOCK(table_lock);
    }
    return r;
}

void __stdio_exit(void)
{
    fflush(0);
}

static int parse_mode(const char *mode, int *oflags)
{
    int flags, plus = strchr(mode, '+') != 0;
    switch (mode[0]) {
    case 'r':
        flags = F_READ | (plus ? F_WRITE : 0);
        *oflags = plus ? O_RDWR : O_RDONLY;
        break;
    case 'w':
        flags = F_WRITE | (plus ? F_READ : 0);
        *oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
        break;
    case 'a':
        flags = F_WRITE | F_APPEND | (plus ? F_READ : 0);
        *oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
        break;
    default:
        return 0;
    }
    return flags;
}

static FILE *open_into(FILE *f, const char *path, const char *mode)
{
    int oflags, flags = parse_mode(mode, &oflags), fd;
    if (!flags) {
        errno = EINVAL;
        return 0;
    }
    fd = open(path, oflags, 0666);
    if (fd < 0)
        return 0;
    f->fd = fd;
    f->flags = flags | F_OPEN;
    f->buf = 0;
    f->cap = f->pos = f->len = 0;
    f->unget = -1;
    return f;
}

FILE *fopen(const char *path, const char *mode)
{
    FILE *f = new_stream();
    if (f && !open_into(f, path, mode)) {
        int e = errno;
        free_stream(f);
        errno = e;
        f = 0;
    }
    return f;
}

/* Closes the stream but keeps its FILE (freopen's first half). */
static int fclose_nolock(FILE *f)
{
    int r = flush_out(f);
    if (f->sync) {
        f->sync(f, f->sync_ctx, 1);
        f->sync = 0;
        f->sync_ctx = 0;
    }
    if (close(f->fd) < 0)
        r = EOF;
    if (f->flags & F_OWNBUF)
        free(f->buf);
    f->flags = 0;
    f->buf = 0;
    f->cap = f->pos = f->len = 0;
    f->unget = -1;
    return r;
}

int fclose(FILE *f)
{
    int r;
    FLOCK(f);
    r = fclose_nolock(f);
    FUNLOCK(f);
    free_stream(f);
    return r;
}

FILE *freopen(const char *path, const char *mode, FILE *f)
{
    /* (the same stream again: closed, not freed) */
    int was = f->fd, fd = -1, oflags, flags = parse_mode(mode, &oflags);
    FLOCK(f);
    if (!path && flags) {
        /* the same file in another mode (C23 7.23.5.4p3): opened again through its descriptor before that is
           closed */
        char self[40];
        flush_out(f);
        sprintf(self, "/proc/self/fd/%d", f->fd);
        fd = open(self, oflags & ~(O_CREAT | O_TRUNC));
    }
    fclose_nolock(f);
    if (path ? !open_into(f, path, mode) : fd < 0 || !flags) {
        FUNLOCK(f);
        free_stream(f);
        return 0;
    }
    if (!path) {
        f->fd = fd;
        f->flags = flags | F_OPEN;
    }
    /* a standard stream keeps its descriptor: freopen(path, "w", stdout) and then a child writes to 1 */
    if (f >= files && f < files + 3 && f->fd != was && dup2(f->fd, was) == was) {
        close(f->fd);
        f->fd = was;
    }
    FUNLOCK(f);
    return f;
}

static int fill(FILE *f)
{
    long n;
    if (!(f->flags & F_READ) || (f->flags & F_EOF))
        return EOF;
    if (f->flags & F_WRITING)
        flush_out(f);
    prepare(f);
    if (f == __stdin)
        flush_out(__stdout);
    n = read(f->fd, f->buf, f->cap);
    if (n <= 0) {
        f->flags |= n == 0 ? F_EOF : F_ERR;
        f->pos = f->len = 0;
        return EOF;
    }
    f->flags |= F_READING;
    f->pos = 0;
    f->len = (size_t)n;
    return 0;
}

static int fgetc_nolock(FILE *f)
{
    if (f->unget >= 0) {
        int c = f->unget;
        f->unget = -1;
        return c;
    }
    if (f->pos >= f->len || !(f->flags & F_READING))
        if (fill(f))
            return EOF;
    return (unsigned char)f->buf[f->pos++];
}

int fgetc(FILE *f)
{
    int r;
    FLOCK(f);
    r = fgetc_nolock(f);
    FUNLOCK(f);
    return r;
}

int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(__stdin); }

static int ungetc_nolock(int c, FILE *f)
{
    if (c == EOF || f->unget >= 0)
        return EOF;
    f->unget = (unsigned char)c;
    f->flags &= ~F_EOF;
    return c;
}

int ungetc(int c, FILE *f)
{
    int r;
    FLOCK(f);
    r = ungetc_nolock(c, f);
    FUNLOCK(f);
    return r;
}

static size_t fread_nolock(void *buf, size_t size, size_t count, FILE *f)
{
    size_t total = size * count, done = 0;
    char *p = buf;
    if (total == 0)
        return 0;
    while (done < total) {
        size_t avail;
        if (f->unget >= 0) {
            p[done++] = (char)f->unget;
            f->unget = -1;
            continue;
        }
        if (!(f->flags & F_READING) || f->pos >= f->len) {
            /* large reads bypass the buffer */
            if (total - done >= BUFSIZ && (f->flags & F_READ) && !(f->flags & F_EOF)) {
                long n;
                if (f->flags & F_WRITING)
                    flush_out(f);
                n = read(f->fd, p + done, total - done);
                if (n <= 0) {
                    f->flags |= n == 0 ? F_EOF : F_ERR;
                    break;
                }
                done += (size_t)n;
                continue;
            }
            if (fill(f))
                break;
        }
        avail = f->len - f->pos;
        if (avail > total - done)
            avail = total - done;
        memcpy(p + done, f->buf + f->pos, avail);
        f->pos += avail;
        done += avail;
    }
    return done / size;
}

size_t fread(void *buf, size_t size, size_t count, FILE *f)
{
    size_t r;
    FLOCK(f);
    r = fread_nolock(buf, size, count, f);
    FUNLOCK(f);
    return r;
}

static void put_bytes(FILE *f, const char *s, size_t n)
{
    if (!(f->flags & F_WRITE)) {
        f->flags |= F_ERR;
        return;
    }
    if (f->flags & F_READING)
        drop_in(f);
    prepare(f);
    f->flags |= F_WRITING;
    if (f->flags & F_UNBUF) {
        f->pos = 0;
        while (n) {
            long w = write(f->fd, s, n);
            if (w <= 0) {
                f->flags |= F_ERR;
                break;
            }
            s += w;
            n -= (size_t)w;
        }
        f->flags &= ~F_WRITING;
        return;
    }
    if (n >= f->cap) {
        /* a block at least as large as the buffer: what the buffer holds, then the block straight to the file (it went
           through the buffer, a write of 4 KB at a time: 262,144 system calls for 1 GB in 64 KB pieces, glibc 32,768) */
        if (f->pos && flush_out(f))
            return;
        f->pos = 0;
        while (n) {
            long w = write(f->fd, s, n);
            if (w <= 0) {
                f->flags |= F_ERR;
                break;
            }
            s += w;
            n -= (size_t)w;
        }
        f->flags &= ~F_WRITING;
        return;
    }
    while (n) {
        size_t room = f->cap - f->pos;
        if (room == 0) {
            if (flush_out(f))
                return;
            f->flags |= F_WRITING;
            continue;
        }
        if (room > n)
            room = n;
        memcpy(f->buf + f->pos, s, room);
        f->pos += room;
        s += room;
        n -= room;
    }
}

static size_t fwrite_nolock(const void *buf, size_t size, size_t count, FILE *f)
{
    size_t total = size * count;
    if (total == 0)
        return 0;
    put_bytes(f, buf, total);
    if ((f->flags & F_LINE) && memchr(buf, '\n', total))
        flush_out(f);
    return (f->flags & F_ERR) ? 0 : count;
}

size_t fwrite(const void *buf, size_t size, size_t count, FILE *f)
{
    size_t r;
    FLOCK(f);
    r = fwrite_nolock(buf, size, count, f);
    FUNLOCK(f);
    return r;
}

static int fputc_nolock(int c, FILE *f)
{
    char ch = (char)c;
    if ((f->flags & (F_WRITE | F_WRITING | F_UNBUF | F_LINE)) == (F_WRITE | F_WRITING) && f->pos < f->cap) {
        f->buf[f->pos++] = ch;
        return (unsigned char)c;
    }
    put_bytes(f, &ch, 1);
    if (c == '\n' && (f->flags & F_LINE))
        flush_out(f);
    return (f->flags & F_ERR) ? EOF : (unsigned char)c;
}

int fputc(int c, FILE *f)
{
    int r;
    FLOCK(f);
    r = fputc_nolock(c, f);
    FUNLOCK(f);
    return r;
}

int putc(int c, FILE *f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, __stdout); }

static int fputs_nolock(const char *s, FILE *f)
{
    size_t n = strlen(s);
    if (n && fwrite(s, 1, n, f) != n)
        return EOF;
    return 0;
}

int fputs(const char *s, FILE *f)
{
    int r;
    FLOCK(f);
    r = fputs_nolock(s, f);
    FUNLOCK(f);
    return r;
}

int puts(const char *s)
{
    int r;
    FLOCK(__stdout);
    r = fputs(s, __stdout) == EOF || fputc('\n', __stdout) == EOF ? EOF : 0;
    FUNLOCK(__stdout);
    return r;
}

static char *fgets_nolock(char *s, int n, FILE *f)
{
    int i = 0, c = 0;
    if (n <= 0)
        return 0;
    while (i < n - 1) {
        c = fgetc(f);
        if (c == EOF)
            break;
        s[i++] = (char)c;
        if (c == '\n')
            break;
    }
    if (i == 0)
        return 0;
    s[i] = 0;
    return s;
}

char *fgets(char *s, int n, FILE *f)
{
    char *r;
    FLOCK(f);
    r = fgets_nolock(s, n, f);
    FUNLOCK(f);
    return r;
}

char *gets(char *s)
{
    int i = 0, c;
    while ((c = getchar()) != EOF && c != '\n')
        s[i++] = (char)c;
    if (c == EOF && i == 0)
        return 0;
    s[i] = 0;
    return s;
}

/* ---- positioning ---- */

static int fseek_nolock(FILE *f, long off, int whence)
{
    if (flush_out(f))
        return -1;
    drop_in(f);
    f->flags &= ~F_EOF;
    return lseek(f->fd, off, whence) < 0 ? -1 : 0;
}

int fseek(FILE *f, long off, int whence)
{
    int r;
    FLOCK(f);
    r = fseek_nolock(f, off, whence);
    FUNLOCK(f);
    return r;
}

static long ftell_nolock(FILE *f)
{
    long at = lseek(f->fd, 0, SEEK_CUR);
    if (at < 0)
        return -1;
    if (f->flags & F_WRITING)
        return at + (long)f->pos;
    if (f->flags & F_READING)
        at -= (long)(f->len - f->pos);
    if (f->unget >= 0)
        at--;
    return at;
}

long ftell(FILE *f)
{
    long r;
    FLOCK(f);
    r = ftell_nolock(f);
    FUNLOCK(f);
    return r;
}

void rewind(FILE *f)
{
    fseek(f, 0, SEEK_SET);
    f->flags &= ~F_ERR;
}

int fgetpos(FILE *f, fpos_t *pos)
{
    *pos = ftell(f);
    return *pos < 0 ? -1 : 0;
}

int fsetpos(FILE *f, const fpos_t *pos)
{
    return fseek(f, *pos, SEEK_SET);
}

int feof(FILE *f) { return (f->flags & F_EOF) != 0; }
int ferror(FILE *f) { return (f->flags & F_ERR) != 0; }
void clearerr(FILE *f) { f->flags &= ~(F_EOF | F_ERR); }

static int setvbuf_nolock(FILE *f, char *buf, int mode, size_t size)
{
    if (f->buf)
        return -1;
    f->flags &= ~(F_LINE | F_UNBUF);
    if (mode == _IONBF) {
        f->flags |= F_UNBUF;
    } else {
        if (mode == _IOLBF)
            f->flags |= F_LINE;
        if (buf && size) {
            f->buf = buf;
            f->cap = size;
        }
    }
    if (f == __stdout)
        std_ready = 1;
    return 0;
}

int setvbuf(FILE *f, char *buf, int mode, size_t size)
{
    int r;
    FLOCK(f);
    r = setvbuf_nolock(f, buf, mode, size);
    FUNLOCK(f);
    return r;
}

void setbuf(FILE *f, char *buf)
{
    setvbuf(f, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}

/* a file by unlink, a directory (which must be empty) by rmdir: unlink says EISDIR of one (Linux) or EPERM (macOS) */
#ifdef EISDIR /* (the Linux and the macOS library; the freestanding one has neither the number nor rmdir) */
int rmdir(const char *path);
int remove(const char *path)
{
    int r = unlink(path), e;
    if (r == 0 || (errno != EISDIR && errno != EPERM))
        return r;
    e = errno;
    r = rmdir(path);
    if (r && errno == ENOTDIR)
        errno = e; /* (no directory after all: unlink's reason stands) */
    return r;
}
#else
int remove(const char *path) { return unlink(path); }
#endif
int rename(const char *from, const char *to) { return __rename(from, to); }

char *tmpnam(char *s)
{
    static char buf[L_tmpnam];
    static int counter;
    if (!s)
        s = buf;
    sprintf(s, "/tmp/mcc%d_%d", __getpid(), counter++);
    return s;
}

FILE *tmpfile(void)
{
    char name[L_tmpnam];
    FILE *f;
    tmpnam(name);
    f = fopen(name, "w+");
    if (f)
        unlink(name);
    return f;
}

void perror(const char *s)
{
    int e = errno;
    FLOCK(__stderr);
    if (s && *s) {
        fputs(s, __stderr);
        fputs(": ", __stderr);
    }
    fputs(strerror(e), __stderr);
    fputc('\n', __stderr);
    FUNLOCK(__stderr);
}

/* ---- formatted output ---- */

static void file_out(void *ctx, const char *s, size_t n)
{
    put_bytes(ctx, s, n);
}

static int vfprintf_nolock(FILE *f, const char *fmt, va_list ap)
{
    int n = __vformat(file_out, f, fmt, ap);
    if ((f->flags & F_LINE) && f->pos && memchr(f->buf, '\n', f->pos))
        flush_out(f);
    return (f->flags & F_ERR) ? -1 : n;
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    int r;
    FLOCK(f);
    r = vfprintf_nolock(f, fmt, ap);
    FUNLOCK(f);
    return r;
}

int vprintf(const char *fmt, va_list ap)
{
    return vfprintf(__stdout, fmt, ap);
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vfprintf(__stdout, fmt, ap);
    va_end(ap);
    return n;
}

static void str_out(void *ctx, const char *s, size_t n)
{
    char **p = ctx;
    memcpy(*p, s, n);
    *p += n;
}

int vsprintf(char *s, const char *fmt, va_list ap)
{
    char *p = s;
    int n = __vformat(str_out, &p, fmt, ap);
    *p = 0;
    return n;
}

int sprintf(char *s, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsprintf(s, fmt, ap);
    va_end(ap);
    return n;
}

/* ---- formatted input ---- */

typedef struct In {
    FILE *f;
    const char *s;
    int count; /* characters consumed */
} In;

static int in_get(In *in)
{
    int c;
    if (in->f) {
        c = fgetc(in->f);
    } else {
        c = *in->s ? (unsigned char)*in->s++ : EOF;
    }
    if (c != EOF)
        in->count++;
    return c;
}

static void in_unget(In *in, int c)
{
    if (c == EOF)
        return;
    in->count--;
    if (in->f)
        ungetc(c, in->f);
    else
        in->s--;
}

static int is_space(int c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static int vscan(In *in, const char *fmt, va_list ap)
{
    int assigned = 0, c;
    for (; *fmt; fmt++) {
        int suppress = 0, width = 0, length = 0, conv;
        if (is_space((unsigned char)*fmt)) {
            while (is_space(c = in_get(in)))
                ;
            in_unget(in, c);
            continue;
        }
        if (*fmt != '%') {
            c = in_get(in);
            if (c != (unsigned char)*fmt) {
                in_unget(in, c);
                return assigned ? assigned : (c == EOF ? EOF : 0);
            }
            continue;
        }
        fmt++;
        if (*fmt == '*') {
            suppress = 1;
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        for (;; fmt++) { /* hh is 'H'; l, ll, z, j, t and q all mean 64 bits */
            if (*fmt == 'h')
                length = length == 'h' ? 'H' : 'h';
            else if (*fmt == 'l' || *fmt == 'z' || *fmt == 'j' || *fmt == 't' || *fmt == 'q')
                length = 'l';
            else if (*fmt == 'L')
                length = 'L';
            else
                break;
        }
        conv = *fmt;
        if (!conv)
            break;
        if (conv == '%') {
            while (is_space(c = in_get(in)))
                ;
            if (c != '%') {
                in_unget(in, c);
                return assigned;
            }
            continue;
        }
        if (conv == 'n') {
            if (suppress)
                ;
            else if (length == 'l')
                *va_arg(ap, long *) = in->count;
            else if (length == 'h')
                *va_arg(ap, short *) = (short)in->count;
            else if (length == 'H')
                *va_arg(ap, signed char *) = (signed char)in->count;
            else
                *va_arg(ap, int *) = in->count;
            continue;
        }
        if (conv != 'c' && conv != '[') {
            while (is_space(c = in_get(in)))
                ;
            in_unget(in, c);
        }
        switch (conv) {
        case 'c': {
            char *dst = suppress ? 0 : va_arg(ap, char *);
            int n = width ? width : 1, i;
            for (i = 0; i < n; i++) {
                c = in_get(in);
                if (c == EOF)
                    return assigned ? assigned : EOF;
                if (dst)
                    dst[i] = (char)c;
            }
            if (dst)
                assigned++;
            break;
        }
        case 's': {
            char *dst = suppress ? 0 : va_arg(ap, char *);
            int i = 0;
            for (;;) {
                c = in_get(in);
                if (c == EOF || is_space(c) || (width && i >= width)) {
                    in_unget(in, c);
                    break;
                }
                if (dst)
                    dst[i] = (char)c;
                i++;
            }
            if (i == 0)
                return assigned ? assigned : EOF;
            if (dst) {
                dst[i] = 0;
                assigned++;
            }
            break;
        }
        case '[': {
            char *dst = suppress ? 0 : va_arg(ap, char *);
            char set[256];
            int negate = 0, i = 0;
            memset(set, 0, sizeof set);
            fmt++;
            if (*fmt == '^') {
                negate = 1;
                fmt++;
            }
            if (*fmt == ']') {
                set[']'] = 1;
                fmt++;
            }
            for (; *fmt && *fmt != ']'; fmt++) {
                if (fmt[1] == '-' && fmt[2] && fmt[2] != ']') {
                    int k;
                    for (k = (unsigned char)fmt[0]; k <= (unsigned char)fmt[2]; k++)
                        set[k] = 1;
                    fmt += 2;
                } else {
                    set[(unsigned char)*fmt] = 1;
                }
            }
            for (;;) {
                c = in_get(in);
                if (c == EOF || set[c] == negate || (width && i >= width)) {
                    in_unget(in, c);
                    break;
                }
                if (dst)
                    dst[i] = (char)c;
                i++;
            }
            if (i == 0)
                return assigned;
            if (dst) {
                dst[i] = 0;
                assigned++;
            }
            break;
        }
        case 'd':
        case 'i':
        case 'u':
        case 'o':
        case 'x':
        case 'X':
        case 'p': {
            unsigned long v = 0;
            int neg = 0, base = conv == 'o' ? 8 : conv == 'x' || conv == 'X' || conv == 'p' ? 16 : 10, any = 0;
            int left = width ? width : 1 << 30;
            c = in_get(in);
            if ((c == '-' || c == '+') && left > 0) {
                neg = c == '-';
                c = in_get(in);
                left--;
            }
            if (c == '0' && left > 0 && (conv == 'i' || base == 16)) {
                any = 1;
                c = in_get(in);
                left--;
                if ((c == 'x' || c == 'X') && left > 0) {
                    base = 16;
                    c = in_get(in);
                    left--;
                } else if (conv == 'i') {
                    base = 8;
                }
            }
            for (; left > 0; left--) {
                int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                        c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
                if (d >= base)
                    break;
                v = v * (unsigned long)base + (unsigned long)d;
                any = 1;
                c = in_get(in);
            }
            in_unget(in, c);
            if (!any)
                return assigned ? assigned : (c == EOF ? EOF : 0);
            if (neg)
                v = 0 - v;
            if (!suppress) {
                if (conv == 'p')
                    *va_arg(ap, void **) = (void *)v;
                else if (length == 'l')
                    *va_arg(ap, long *) = (long)v;
                else if (length == 'h')
                    *va_arg(ap, short *) = (short)v;
                else if (length == 'H')
                    *va_arg(ap, signed char *) = (signed char)v;
                else
                    *va_arg(ap, int *) = (int)v;
                assigned++;
            }
            break;
        }
        case 'e':
        case 'E':
        case 'f':
        case 'g':
        case 'G':
        case 'F':
        case 'a':
        case 'A': {
            char buf[128];
            int i = 0, seen_digit = 0, seen_dot = 0, seen_e = 0, hex = 0, word = 0;
            int left = width && width < 127 ? width : 127;
            for (; i < left; i++) {
                int sign0 = i == 0 || (i == 1 && (buf[0] == '+' || buf[0] == '-'));
                c = in_get(in);
                if (word) {
                    /* "inf", "infinity", "nan", "nan(chars)" (as strtod; glibc's scanf takes them too) */
                    int lc = c >= 'A' && c <= 'Z' ? c + 32 : c;
                    const char *w = (buf[i - word] | 32) == 'i' ? "infinity" : "nan";
                    if (word < (int)strlen(w) && lc == w[word])
                        word++;
                    else if (w[0] == 'n' && (word == 3 ? c == '(' : word > 3 && c != ' ' && c != '\n'))  /* nan(chars) */
                        word++;
                    else {
                        in_unget(in, c);
                        break;
                    }
                    buf[i] = (char)c;
                    if (c == ')')
                        { i++; break; }
                    continue;
                }
                if (sign0 && !seen_digit && !seen_dot && (c == 'i' || c == 'I' || c == 'n' || c == 'N')) {
                    word = 1;
                    buf[i] = (char)c;
                    continue;
                }
                if (c >= '0' && c <= '9')
                    seen_digit = 1;
                else if (hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) && !seen_e)
                    seen_digit = 1;
                else if ((c == 'x' || c == 'X') && !hex && seen_digit && i >= 1 && buf[i - 1] == '0' && (i == 1 || (i == 2 && (buf[0] == '+' || buf[0] == '-'))))
                    hex = 1;
                else if ((c == '+' || c == '-') && (i == 0 || buf[i - 1] == 'e' || buf[i - 1] == 'E' || buf[i - 1] == 'p' || buf[i - 1] == 'P'))
                    ;
                else if (c == '.' && !seen_dot && !seen_e)
                    seen_dot = 1;
                else if ((hex ? (c == 'p' || c == 'P') : (c == 'e' || c == 'E')) && seen_digit && !seen_e)
                    seen_e = 1;
                else {
                    in_unget(in, c);
                    break;
                }
                buf[i] = (char)c;
            }
            buf[i] = 0;
            if (word) {
                /* a whole name, or nothing was a number */
                const char *t = buf + (buf[0] == '+' || buf[0] == '-');
                int n = (int)strlen(t), ok = ((t[0] | 32) == 'i' && (n == 3 || n == 8)) || ((t[0] | 32) == 'n' && (n == 3 || (n > 4 && t[3] == '(' && t[n - 1] == ')')));
                if (!ok)
                    return assigned ? assigned : 0;
                seen_digit = 1;
            }
            if (!seen_digit)
                return assigned ? assigned : (c == EOF ? EOF : 0);
            if (!word && i > 0 && (buf[i - 1] == 'x' || buf[i - 1] == 'X' || (seen_e && (buf[i - 1] == 'e' || buf[i - 1] == 'E' ||
                buf[i - 1] == 'p' || buf[i - 1] == 'P' || buf[i - 1] == '+' || buf[i - 1] == '-'))))
                return assigned; /* "0x", "2.5e", "1e+": the characters read cannot be given back, so no number (as glibc) */
            if (!suppress) {
                double d = strtod(buf, 0);
                if (length == 'l' || length == 'L')
                    *va_arg(ap, double *) = d;
                else
                    *va_arg(ap, float *) = (float)d;
                assigned++;
            }
            break;
        }
        default:
            return assigned;
        }
    }
    return assigned;
}

int sscanf(const char *s, const char *fmt, ...)
{
    In in;
    va_list ap;
    int n;
    in.f = 0;
    in.s = s;
    in.count = 0;
    va_start(ap, fmt);
    n = vscan(&in, fmt, ap);
    va_end(ap);
    return n;
}

int fscanf(FILE *f, const char *fmt, ...)
{
    In in;
    va_list ap;
    int n;
    in.f = f;
    in.s = 0;
    in.count = 0;
    va_start(ap, fmt);
    FLOCK(f);
    n = vscan(&in, fmt, ap);
    FUNLOCK(f);
    va_end(ap);
    return n;
}

int scanf(const char *fmt, ...)
{
    In in;
    va_list ap;
    int n;
    in.f = __stdin;
    in.s = 0;
    in.count = 0;
    va_start(ap, fmt);
    FLOCK(__stdin);
    n = vscan(&in, fmt, ap);
    FUNLOCK(__stdin);
    va_end(ap);
    return n;
}

#if defined(__linux__) || defined(__MCC_POSIX__)
/* ---- what POSIX and common practice add ---- */

#include <sys/wait.h>
#ifdef __mcc_windows__
#include <spawn.h>
#endif


int fileno(FILE *f) { return f->fd; }

FILE *fdopen(int fd, const char *mode)
{
    int oflags, flags = parse_mode(mode, &oflags);
    if (!flags) {
        errno = EINVAL;
        return 0;
    }
    {
        FILE *f = new_stream();
        if (f) {
            f->fd = fd;
            f->buf = 0;
            f->cap = f->pos = f->len = 0;
            f->unget = -1;
            f->flags = flags | F_OPEN;
        }
        return f;
    }
}

typedef struct Bounded {
    char *p;
    size_t left;
} Bounded;

static void bounded_out(void *ctx, const char *s, size_t n)
{
    Bounded *b = ctx;
    if (n > b->left)
        n = b->left;
    memcpy(b->p, s, n);
    b->p += n;
    b->left -= n;
}

int vsnprintf(char *s, size_t n, const char *fmt, va_list ap)
{
    Bounded b;
    int r;
    b.p = s;
    b.left = n ? n - 1 : 0;
    r = __vformat(bounded_out, &b, fmt, ap);
    if (n)
        *b.p = 0;
    return r;
}

int snprintf(char *s, size_t n, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vsnprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}

int vasprintf(char **out, const char *fmt, va_list ap)
{
    va_list again;
    int n;
    va_copy(again, ap);
    n = vsnprintf(0, 0, fmt, again);
    va_end(again);
    *out = malloc((size_t)n + 1);
    if (!*out)
        return -1;
    return vsnprintf(*out, (size_t)n + 1, fmt, ap);
}

int asprintf(char **out, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vasprintf(out, fmt, ap);
    va_end(ap);
    return r;
}

int vdprintf(int fd, const char *fmt, va_list ap)
{
    char *s;
    int n = vasprintf(&s, fmt, ap), done = 0;
    if (n < 0)
        return -1;
    while (done < n) {
        long w = write(fd, s + done, (size_t)(n - done));
        if (w < 0) {
            if (errno == EINTR)
                continue;
            n = -1;
            break;
        }
        done += (int)w;
    }
    free(s);
    return n;
}

int dprintf(int fd, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vdprintf(fd, fmt, ap);
    va_end(ap);
    return r;
}

int vsscanf(const char *s, const char *fmt, va_list ap)
{
    In in;
    in.f = 0;
    in.s = s;
    in.count = 0;
    return vscan(&in, fmt, ap);
}

static int vfscanf_nolock(FILE *f, const char *fmt, va_list ap)
{
    In in;
    in.f = f;
    in.s = 0;
    in.count = 0;
    return vscan(&in, fmt, ap);
}

int vfscanf(FILE *f, const char *fmt, va_list ap)
{
    int r;
    FLOCK(f);
    r = vfscanf_nolock(f, fmt, ap);
    FUNLOCK(f);
    return r;
}

static ssize_t getdelim_nolock(char **line, size_t *cap, int delim, FILE *f)
{
    size_t n = 0;
    int c;
    if (!*line)
        *cap = 0;
    while ((c = fgetc(f)) != EOF) {
        if (n + 2 > *cap) {
            size_t want = *cap ? *cap * 2 : 120;
            char *p = realloc(*line, want);
            if (!p)
                return -1;
            *line = p;
            *cap = want;
        }
        (*line)[n++] = (char)c;
        if (c == delim)
            break;
    }
    if (!n)
        return -1;
    (*line)[n] = 0;
    return (ssize_t)n;
}

ssize_t getdelim(char **line, size_t *cap, int delim, FILE *f)
{
    ssize_t r;
    FLOCK(f);
    r = getdelim_nolock(line, cap, delim, f);
    FUNLOCK(f);
    return r;
}

ssize_t getline(char **line, size_t *cap, FILE *f) { return getdelim(line, cap, '\n', f); }

int fseeko(FILE *f, off_t off, int whence) { return fseek(f, off, whence); }
off_t ftello(FILE *f) { return ftell(f); }
void setlinebuf(FILE *f) { setvbuf(f, 0, _IOLBF, 0); }
void setbuffer(FILE *f, char *buf, size_t size) { setvbuf(f, buf, buf ? _IOFBF : _IONBF, size); }

int getc_unlocked(FILE *f) { return fgetc(f); }
int fgetc_unlocked(FILE *f) { return fgetc(f); }
int putc_unlocked(int c, FILE *f) { return fputc(c, f); }
int fputc_unlocked(int c, FILE *f) { return fputc(c, f); }
int getchar_unlocked(void) { return fgetc(__stdin); }
int putchar_unlocked(int c) { return fputc(c, __stdout); }
int fputs_unlocked(const char *s, FILE *f) { return fputs(s, f); }
char *fgets_unlocked(char *s, int n, FILE *f) { return fgets(s, n, f); }
size_t fwrite_unlocked(const void *buf, size_t size, size_t count, FILE *f) { return fwrite(buf, size, count, f); }
size_t fread_unlocked(void *buf, size_t size, size_t count, FILE *f) { return fread(buf, size, count, f); }
int fflush_unlocked(FILE *f) { return fflush(f); }
int feof_unlocked(FILE *f) { return feof(f); }
int ferror_unlocked(FILE *f) { return ferror(f); }
int fileno_unlocked(FILE *f) { return f->fd; }
void clearerr_unlocked(FILE *f) { clearerr(f); }
void flockfile(FILE *f)
{
    (void)f;
    FLOCK(f);
}
void funlockfile(FILE *f)
{
    (void)f;
    FUNLOCK(f);
}
char *ctermid(char *s)
{
    static char buf[16];
    return strcpy(s ? s : buf, "/dev/tty");
}

FILE *popen(const char *cmd, const char *mode)
{
    int p[2], reading = mode[0] == 'r', pid;
    FILE *f;
    if (pipe(p) < 0)
        return 0;
    f = fdopen(p[reading ? 0 : 1], mode);
    if (!f) {
        close(p[0]);
        close(p[1]);
        return 0;
    }
#ifdef __mcc_windows__ /* (a fork there copies the memory) */
    {
        char *argv[] = {(char *)"sh", (char *)"-c", (char *)cmd, 0};
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, p[reading ? 1 : 0], reading ? 1 : 0);
        posix_spawn_file_actions_addclose(&fa, p[0]);
        posix_spawn_file_actions_addclose(&fa, p[1]);
        if (posix_spawn(&pid, "/bin/sh", &fa, 0, argv, environ))
            pid = -1;
        posix_spawn_file_actions_destroy(&fa);
    }
#else
    pid = fork();
#endif
    if (pid < 0) {
        close(p[reading ? 1 : 0]);
        fclose(f);
        return 0;
    }
    if (pid == 0) {
        dup2(p[reading ? 1 : 0], reading ? 1 : 0);
        close(p[0]);
        close(p[1]);
#ifdef __MCC_POSIX__
        execlp("sh", "sh", "-c", cmd, (char *)0); /* the shell on PATH: the toolchain's own when it leads */
#endif
        execl("/bin/sh", "sh", "-c", cmd, (char *)0);
        _exit(127);
    }
    close(p[reading ? 1 : 0]);
    f->child = pid;
    return f;
}

int pclose(FILE *f)
{
    int pid = f->child, status;
    fclose(f);
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return status;
}
#endif
