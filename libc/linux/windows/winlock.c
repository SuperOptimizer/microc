/* winlock.c - flock. A lock of Windows (LockFileEx) belongs to the process that took it; one of flock's to the open file,
   which children inherit: "exec 9>f; flock -n 9" is a lock that a child takes and that stays when it has ended. So who holds
   what stands in a page of shared memory for each file that is locked, found by its name (made of the file's number), and an
   open file is known there by a number of its own. The number is good as long as an event of that name exists: every process
   that has the open file has a handle of it, given on by fork and at the start of a program with the file's own, and when
   the last is closed, however that process ended, the lock is gone. Only programs of this library look there; so whoever
   takes a lock takes Windows' too, as long as it runs, for others (and earlier versions of this library). */
#include "win.h"

struct owner { U8 id; U4 pid, ex; };
#define NOWNER 255 /* a page */
struct table { int n, left; /* left: a process may still have Windows' lock, though the lock was given up by another */ long none; struct owner o[NOWNER]; };
_Static_assert(sizeof(struct table) == 4096);

static void name(W *o, const char *what, U4 vol, U8 id)
{
    static const char hex[] = "0123456789abcdef";
    for (const char *p = "Local\\mcc-flock-"; *p; ) *o++ = (W)*p++;
    while (*what) *o++ = (W)*what++;
    for (int i = 28; i >= 0; i -= 4) *o++ = (W)hex[vol >> i & 15];
    for (int i = 60; i >= 0; i -= 4) *o++ = (W)hex[id >> i & 15];
    *o = 0;
}
/* one that no other open file has: of the process, the time and a count */
static U8 number(void)
{
    static volatile U4 count;
    U8 t = 0, h;
    K(GetSystemTimePreciseAsFileTime, L(&t));
    h = (t ^ (U8)K0(GetCurrentProcessId) << 40) + __atomic_add_fetch(&count, 1, __ATOMIC_SEQ_CST) * 0x9e3779b97f4a7c15ul;
    h = (h ^ h >> 30) * 0xbf58476d1ce4e5b9ul; h = (h ^ h >> 27) * 0x94d049bb133111ebul;
    return (h ^ h >> 31) | 1;
}
static int file_id(struct ofd *o, U4 *vol, U8 *id)
{
    U4 f[13]; /* BY_HANDLE_FILE_INFORMATION */
    if (!(int)K(GetFileInformationByHandle, o->h, L(f))) return 0;
    *vol = f[7]; *id = (U8)f[11] << 32 | f[12];
    return 1;
}
/* the open file gets its number, and the handles that keep the table and the number there: before another process gets the
   file, for what that one does must last when it is gone. 0: Windows gives none, and a lock is the process's own */
int __w_lock_id(struct ofd *o)
{
    W w[64];
    U4 vol;
    U8 id;
    __lock(&o->lock);
    if (!o->id && file_id(o, &vol, &id)) {
        const U8 me = number();
        name(w, "t", vol, id);
        const long tab = K(CreateFileMappingW, -1, L(__w_inherit), 4, 0, 4096, L(w));
        name(w, "o", 0, me);
        const long tok = tab ? K(CreateEventW, L(__w_inherit), 1, 0, L(w)) : 0;
        if (tok) { o->tab = tab; o->tok = tok; o->id = me; }
        else if (tab) K(CloseHandle, tab);
    }
    __unlock(&o->lock);
    return o->id && o->tok && o->tab;
}
static int there(U8 id)
{
    W w[64];
    name(w, "o", 0, id);
    const long h = K(OpenEventW, 0x100000 /* to wait */, 0, L(w));
    if (h) K(CloseHandle, h);
    return h != 0 || __w_last() != 2;
}

#define AT (LOCKED - 16)
long __w_flock(struct ofd *o, long op) /* 1 shared, 2 exclusive, 8 unlock; 4 without waiting */
{
    const int ex = (op & 2) != 0, un = (op & 8) != 0;
    W w[64];
    U4 vol;
    U8 id;
    if ((op & ~4L) != 1 && (op & ~4L) != 2 && (op & ~4L) != 8) return -EINVAL;
    struct table *t = 0;
    long mutex = 0, r = 0;
    if (__w_lock_id(o) && file_id(o, &vol, &id)) {
        name(w, "m", vol, id);
        if ((mutex = K(CreateMutexW, 0, 0, L(w))) && !(t = (struct table *)K(MapViewOfFile, o->tab, 6, 0, 0, 0))) K(CloseHandle, mutex);
    }
    if (!t) { /* as the process's own */
        __w_lock_range(o, 8, AT, 1); /* (what it held is given up, or turned into the other kind) */
        return un ? 0 : __w_lock_range(o, ex | ((op & 4) ? 0 : 2), AT, 1);
    }
    for (long waits = 0; ; waits++) {
        int mine = -1, busy = 0;
        K(WaitForSingleObject, mutex, 0xffffffffL);
        for (int i = t->n; i-- > 0; ) {
            if (t->o[i].id == o->id) mine = i;
            else if ((ex || t->o[i].ex) && !un) {
                if (there(t->o[i].id)) busy = 1;
                else { t->o[i] = t->o[t->n - 1]; t->n--; if (mine == t->n) mine = i; }
            }
        }
        r = 0;
        if (mine >= 0 && !un && (int)t->o[mine].ex == ex) goto done; /* it has it already */
        if (mine >= 0) { /* given up, or turned into the other kind: Linux gives up the old one first, too */
            if (t->o[mine].pid != (U4)K0(GetCurrentProcessId)) t->left = 1;
            t->o[mine] = t->o[t->n - 1]; t->n--;
        }
        if (mine >= 0 || un) __w_lock_range(o, 8, AT, 1);
        if (un) goto done;
        r = -EAGAIN;
        if (!busy) {
            r = __w_lock_range(o, ex, AT, 1);
            if (!r && ex) t->left = 0;
            if (r && (t->left || r != -EAGAIN)) r = 0; /* (a file open for appending alone takes none) */
            if (!r) {
                for (int i = t->n; t->n == NOWNER && i-- > 0; ) if (!there(t->o[i].id)) t->o[i] = t->o[t->n - 1], t->n--;
                if (t->n == NOWNER) { __w_lock_range(o, 8, AT, 1); r = -ENOLCK; }
                else { t->o[t->n] = (struct owner){o->id, (U4)K0(GetCurrentProcessId), (U4)ex}; t->n++; }
            }
        }
    done:
        K(ReleaseMutex, mutex);
        if (r != -EAGAIN || (op & 4)) break;
        const struct timespec ms = {0, (waits < 500 ? 2 : 10) * 1000000};
        if (__w_sleep(&ms) == -EINTR) { r = -EINTR; break; }
    }
    K(UnmapViewOfFile, L(t));
    K(CloseHandle, mutex);
    return r;
}
