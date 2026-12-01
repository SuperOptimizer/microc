# libc.sh: what building git asked of the C library and the linker: local time under TZ, inotify, sync_file_range,
# and an archive with two members of one name (git's libgit.a has fsck.o and refs/fsck.o).
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
CC="$M --target=x86_64-linux-gnu -mno-glibc"
$CC -o tz $S/libc/tz.c && is tz "$(./tz | tail -1)" "hash e1bc1f89fa107406"
is tz-date "$(TZ=CET-1CEST,M3.5.0,M10.5.0/3 ./tz | grep -c 'CEST')" "$(./tz | grep -c 'CEST')"
cat > ino.c <<'XEOF'
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <unistd.h>
int main(void)
{
    char buf[4096];
    int fd = inotify_init1(IN_CLOEXEC), wd = inotify_add_watch(fd, ".", IN_CREATE), f;
    struct inotify_event *e = (struct inotify_event *)buf;
    if (fd < 0 || wd < 0) return 1;
    f = open("made", O_CREAT | O_WRONLY, 0644);
    if (write(f, "x", 1) != 1 || sync_file_range(f, 0, 0, SYNC_FILE_RANGE_WRITE) != 0) return 2;
    if (read(fd, buf, sizeof buf) < (long)sizeof *e) return 3;
    printf("%s %d %d %x\n", e->name, (e->mask & IN_CREATE) != 0, inotify_rm_watch(fd, wd), (unsigned)TMPFS_MAGIC);
    return 0;
}
XEOF
$CC -o ino ino.c && is inotify "$(./ino)" "made 1 0 1021994"
mkdir -p one two
echo 'int first(void) { return 1; }' > one/m.c; echo 'int second(void) { return 2; }' > two/m.c
echo 'int first(void), second(void); int main(void) { return first() + second() - 3; }' > main.c
$CC -c one/m.c -o one/m.o && $CC -c two/m.c -o two/m.o && $M elf ar rcs libm2.a one/m.o two/m.o && $CC -o dup main.c libm2.a && ./dup && ok ar-two-members-one-name || bad ar-two-members-one-name
exit 0
