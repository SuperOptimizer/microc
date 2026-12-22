#!/bin/sh
# rootfs/mkgit.sh MCC DIR: build git (git-scm.com, GPL v2; not ours) from its source with MCC for x86-64 Linux against mcc's own
# C library, statically: DIR/linux-x64/git/{bin/git, libexec/git-core, share/git-core/templates}. rootfs/mkhostfs.sh puts that
# under /usr in the image when it is there.
#   EXT=dir   where the unpacked release is: EXT/git-$VERSION (default: build/ext; libc/ext/fetch.sh fetches and checks it)
# git has no configure step that must run: its Makefile is the configuration, and it is run here, by mcc's make and
# mbox's sh with nothing but DIR/bin on PATH, in a copy of the tree. No Perl, Python, Tcl, gettext, expat, OpenSSL or
# Rust: the commands that are C (all the usual ones) and the few that are shell scripts; HTTPS through the libcurl of
# rootfs/mkulibs.sh (git-remote-http, with its BearSSL), ssh through the image's ssh client
# (without that libcurl, no HTTP); SHA-1 and SHA-256 are git's own.
set -e
MCC=$1; D=$2
VERSION=${GIT_VERSION:-2.56.1}
E=${EXT:-build/ext}
Z=$E/git-$VERSION
[ -n "$MCC" ] && [ -n "$D" ] || { echo "usage: rootfs/mkgit.sh MCC DIR" >&2; exit 2; }
[ -f $Z/git.c ] || { echo "mkgit: no $Z (the unpacked release of git $VERSION)" >&2; exit 1; }
case $MCC in /*) ;; *) MCC=$(pwd)/$MCC;; esac
mkdir -p $D/linux-x64; D=$(cd $D && pwd)
X=$D/linux-x64/ext
[ -f $X/lib/libz.a ] || { echo "mkgit: no libz.a in $X/lib (ARCH=x86_64 rootfs/mkulibs.sh)" >&2; exit 1; }
NOCURL=; [ -f $X/lib/libcurl.a ] || { NOCURL=1; echo "mkgit: no libcurl.a in $X/lib: this git will not speak HTTP" >&2; }
O=$D/linux-x64/obj/git
PATH=$D/bin; LC_ALL=C; export PATH LC_ALL
rm -rf $O $D/linux-x64/git
mkdir -p $O $D/linux-x64/git
(cd $Z && tar cf - .) | (cd $O && tar xf -)
cd $O
# Linked dynamically against our own libc.so (the third-party libraries stay the static archives); the interpreter it
# names is the loader beside the compiler's libc.so, so that it runs where it is built (the tests), and rootfs/mkhostfs.sh
# gives it the image's when it puts it there. STATIC=1: linked statically, as it used to be.
LINK=-dynamic; [ -z "$STATIC" ] || LINK=-static
cat > config.mak <<XEOF
CC = $MCC --target=x86_64-linux-gnu -mno-glibc
AR = $MCC ar
CFLAGS = -std=gnu99 -O2
LDFLAGS = $LINK
prefix = /usr
gitexecdir = libexec/git-core
template_dir = share/git-core/templates
sysconfdir = /etc
NO_PERL = 1
NO_PYTHON = 1
NO_TCLTK = 1
NO_GETTEXT = 1
NO_EXPAT = 1
NO_OPENSSL = 1
NO_RUST = 1
NO_ICONV = 1
NO_INSTALL_HARDLINKS = 1
SKIP_DASHED_BUILT_INS = 1
INSTALL_SYMLINKS = 1
ZLIB_PATH = $X
CURL_CFLAGS = -DCURL_STATICLIB -I$X/include
CURL_LDFLAGS = $X/lib/libcurl.a
CURL_CONFIG = false
NO_CURL = $NOCURL
XEOF
make SHELL=$D/bin/sh -j${JOBS:-8} all
make SHELL=$D/bin/sh DESTDIR=$D/linux-x64/git install
# What the image does not get: the commands that are Perl or Python (installed as scripts that only say so), the mail,
# CVS, Subversion, Perforce and web ones, the ftp names of git-remote-http (this libcurl has no FTP), and the servers
# and side programs that are each a whole static program of their own (daemon, http-backend, imap-send, shell, scalar).
G=$D/linux-x64/git/usr
for f in git-archimport git-cvsexportcommit git-cvsimport git-cvsserver git-send-email git-svn git-p4 git-instaweb \
    git-request-pull git-quiltimport git-filter-branch git-web--browse git-remote-ftp git-remote-ftps git-daemon \
    git-http-backend git-imap-send git-shell scalar; do
    rm -f $G/libexec/git-core/$f
done
rm -f $G/bin/git-cvsserver $G/bin/git-shell $G/bin/scalar
rm -rf $G/share/gitweb $G/share/perl5 $G/share/locale
# /etc/gitconfig: the image's ssh is Dropbear's client, which git cannot recognise by asking it (`ssh -G` is OpenSSH's):
# it takes -p PORT like OpenSSH, so say so. git also passes `-o SendEnv=GIT_PROTOCOL`, which that client does not know
# and says so on every connection: git-ssh, a few lines of shell beside git's own programs, leaves that out and is
# what git runs (core.sshCommand; GIT_SSH_COMMAND still takes its place). The pager and the editor are mbox's less and vi.
# (git's LESS=FRX is what that less takes: colours through, nothing paged that fits the screen).
cat > $G/libexec/git-core/git-ssh <<'XEOF'
#!/bin/sh
# git-ssh: ssh as git calls it, without the `-o SendEnv=...` that Dropbear's client does not know (mkgit.sh)
n=$#
while [ $n -gt 0 ]; do
    a=$1; shift; n=$((n - 1))
    if [ "$a" = -o ] && [ $n -gt 0 ]; then
        case $1 in
        SendEnv=*) shift; n=$((n - 1)); continue;;
        esac
    fi
    set -- "$@" "$a"
done
exec ssh "$@"
XEOF
chmod 755 $G/libexec/git-core/git-ssh
mkdir -p $D/linux-x64/git/etc
printf '[ssh]\n\tvariant = ssh\n[core]\n\tsshCommand = /usr/libexec/git-core/git-ssh\n' > $D/linux-x64/git/etc/gitconfig
echo "git: $D/linux-x64/git (git $VERSION, $(wc -c < $G/bin/git) bytes; $(du -sk $D/linux-x64/git | cut -f1) KB in all)"
