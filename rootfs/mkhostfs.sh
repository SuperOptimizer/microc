#!/bin/sh
# rootfs/mkhostfs.sh MCC OUTDIR: a root file system for x86-64 Linux containers in which every program is built by
# MCC from this tree, against our own C library, statically: OUTDIR/rootfs, the same as OUTDIR/hostfs.tar
# (for `docker import`, or the `FROM scratch` Dockerfile written beside it). Nothing of a distribution is in it.
# MCC's directory must hold the tools (rootfs/mkbox.sh: bin/, used here instead of the system's) and the x86-64
# Linux C library (mklxlibc.sh MCC DIR x86_64). What it also holds goes in when it is there: the third-party
# libraries (ARCH=x86_64 rootfs/mkulibs.sh: linux-x64/ext), the CUDA headers and run time (cuda/mkcuda.sh: cuda/include,
# linux-x64/cuda/lib), ssh (rootfs/mkssh.sh: linux-x64/ssh).
#
#   /usr/mcc, /usr/mbox          the compiler (make, lex, yacc, linker, binutils) and the shell + tools
#   /usr/bin                     every tool by name; /bin and /sbin are links to it
#   /usr/linux-x64               the C library: include, lib/crt1.o, lib/libc.a, ext/{include,lib}
#   /usr/cuda                    include: what a .cu file includes; lib64/libcudart.a: the CUDA run time, on the
#                                GPU when NVIDIA's driver is there (libcuda.so.1, which the container run time
#                                brings in) and on the CPU otherwise (cuda/mux)
#   /usr/dropbearmulti           ssh (rootfs/mkssh.sh: Dropbear, not ours, built by mcc from its source): dropbear the
#                                server, dbclient / ssh the client, dropbearkey (scp is mbox's); /usr/bin/start-ssh
#   /usr/bin/dlcheck             says what a driver's libraries import that our dlopen has not (libc/linux/dlcheck.c)
#   /etc/passwd, group, hosts    root alone; /tmp, /root, /proc, /sys, /dev: empty
#   /etc/ssl/certs/ca-certificates.crt   the certificate authorities HTTPS trusts (libcurl reads it): the one
#                                file here that is neither made by mcc nor from this tree. It is a copy of
#                                CACERTS, a file of PEM certificates; by default this machine's own:
#                                /etc/ssl/certs/ca-certificates.crt (Linux) or /etc/ssl/cert.pem (macOS).
#                                CACERTS=none leaves it out. Nothing is downloaded.
# The programs are linked dynamically against our own shared C library, which is also their loader:
#   /usr/lib/libc.so, /usr/lib/ld-mcc-x86_64.so.1   the library and the name programs know it by as their interpreter
#                                (a link); /usr/linux-x64/lib/libc.so (a link): what the image's mcc links against,
#                                which it does by default there, because the loader is at its place (-static: not)
#   /usr/bin/mbox.static         the shell and tools once more, statically linked: what still runs when libc.so is
#                                missing or broken (`/usr/bin/mbox.static sh`; every applet: `mbox.static ls` ...)
# The programs that other scripts built (curl, git, bash, ssh) name the loader of the build tree, so that they run
# there; here they are given the image's (`mcc elf interp`). No GNU C library anywhere.
# STATIC=1: everything linked statically instead, and no shared object or loader in the image (as it was before);
# then the other scripts must have been run with STATIC=1 too.
# SOURCE_DATE_EPOCH: the time every member of the archive carries (so that the same tree, with the same
# certificates, gives the same archive).
set -e
MCC=$1; OUT=$2
[ -n "$MCC" ] && [ -n "$OUT" ] || { echo "usage: rootfs/mkhostfs.sh MCC OUTDIR" >&2; exit 2; }
case $MCC in /*) ;; *) MCC=$PWD/$MCC;; esac
case $OUT in /*) ;; *) OUT=$PWD/$OUT;; esac
D=${MCC%/*}
[ -x $D/bin/sh ] && [ -x $D/bin/tar ] || { echo "mkhostfs: no tools in $D/bin (make tools)" >&2; exit 1; }
[ -f $D/linux-x64/lib/libc.a ] || { echo "mkhostfs: no x86-64 Linux C library in $D/linux-x64 (make x64)" >&2; exit 1; }
# /usr/VERSION: the revision of this tree (what a project pinned to an mcc revision checks), with "+" when it has changes
REV=$(git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
[ "$REV" = unknown ] || git diff --quiet HEAD 2>/dev/null || REV="$REV+"
PATH=$D/bin; LC_ALL=C; export PATH LC_ALL # (LC_ALL: src/*.c in the order the image itself will see them)
R=$OUT/rootfs; T=$OUT/obj
# ssh is in the image only when rootfs/mkssh.sh has built it (SSH=1: and it is an error when it has not)
if [ ! -f $D/linux-x64/ssh/dropbearmulti ] && [ -n "$SSH" ]; then
    echo "mkhostfs: SSH=$SSH, and there is no ssh to put in: $D/linux-x64/ssh/dropbearmulti is not built (rootfs/mkssh.sh; it wants Dropbear's source unpacked under build/ext: README, \"ssh\")" >&2
    exit 1
fi
CC="$MCC --target=x86_64-linux-gnu -mno-glibc ${FPFLAGS--ffast-math}"   # (FPFLAGS: see libc/mklxlibc.sh)
LOADER=/usr/lib/ld-mcc-x86_64.so.1
LINK=-static
if [ -z "$STATIC" ]; then
    [ -f $D/linux-x64/lib/libc.so ] || { echo "mkhostfs: there is no $D/linux-x64/lib/libc.so (make x64; STATIC=1 for an image without it)" >&2; exit 1; }
    LINK="-dynamic -Wl,--dynamic-linker=$LOADER"
fi
EPOCH=${SOURCE_DATE_EPOCH:-1700000000}
rm -rf $R $T $OUT/hostfs.tar
mkdir -p $T/box $R/usr/bin $R/usr/linux-x64/lib $R/etc $R/tmp $R/root $R/proc $R/sys $R/dev

# the two programs
$CC $LINK -o $R/usr/mcc src/*.c
objs=
for f in rootfs/box/*.c; do
    o=$T/box/$(basename ${f%.*}).o
    $CC -c $f -o $o
    objs="$objs $o"
done
$CC $LINK -o $R/usr/mbox $objs
[ -n "$STATIC" ] || $CC -static -o $R/usr/bin/mbox.static $objs
# dlcheck: what a driver's libraries import that the C library's dlopen has not (libc/linux/dlcheck.c)
$CC $LINK -Ilibc/linux -o $R/usr/bin/dlcheck libc/linux/dlcheck.c
# gpuinfo: the GPUs by the CUDA driver API, from a static program: nvidia-smi is a glibc
# program and does not run here (libc/linux/gpuinfo.c)
# (with this tree's revision in it: each image's gpuinfo is a different file, rootfs/tests/hostfs/gpukill.md)
$CC $LINK -DGPUINFO_REV="\"$REV\"" -o $R/usr/bin/gpuinfo libc/linux/gpuinfo.c
# mcuda-smi: memory, utilisation and processes per GPU on the driver's RM API (nvrm/smi.c): no NVML, no nvidia-smi
$CC $LINK -o $R/usr/bin/mcuda-smi nvrm/smi.c
# microbuild: the build tool of every project of ours (microbuild/, vendored by deps.lock; zstd from ext): on PATH, where
# their Makefiles look for it first
if [ -d microbuild/src ] && [ -f $D/linux-x64/ext/lib/libzstd.a ]; then
    $CC $LINK -std=c23 -O2 -D_GNU_SOURCE -isystem $D/linux-x64/ext/include -o $R/usr/bin/microbuild microbuild/src/*.c -L$D/linux-x64/ext/lib -lzstd
fi

# every tool by name. The applet list is the host mbox's: the same source.
for a in $($D/mbox --list); do
    ln -s ../mbox $R/usr/bin/$a
done
for a in mcc make gmake lex flex yacc bison cc; do
    ln -s ../mcc $R/usr/bin/$a
done
# the binutils and the compiler under the names a Makefile written for GNU tools calls
for a in gcc ld ar nm objcopy objdump strip nvcc; do
    ln -s ../mcc $R/usr/bin/x86_64-linux-gnu-$a
    printf '#!/bin/sh\nexec /usr/mcc elf %s "$@"\n' $a > $R/usr/bin/$a
    chmod 755 $R/usr/bin/$a
done
# pkg-config: every library there is lives under one prefix, found from where the script is (/usr/bin/../linux-x64/ext in the
# image; the same from an unpacked rootfs on another machine, which is how ufsm's cmake/hostfs.cmake builds against it). It answers
# what pkg-config's users ask, CMake's FindPkgConfig included: --exists, --modversion, --variable=, --cflags[-only-I|-only-other],
# --libs[-only-l|-only-L|-only-other], --static (the same: everything is static), --version.
cat > $R/usr/bin/pkg-config <<'XEOF'
#!/bin/sh
# pkg-config for the libraries under ../linux-x64/ext beside this script (mkhostfs.sh)
case $0 in */*) b=${0%/*};; *) b=/usr/bin;; esac
X=$(cd "$b/../linux-x64/ext" 2>/dev/null && pwd) || X=/usr/linux-x64/ext
lib() { case $1 in libcurl) echo curl;; libzstd) echo zstd;; zlib) echo z;; libcrypto|openssl) echo crypto;; libjpeg) echo jpeg;; liblz4) echo lz4;; libxxhash) echo xxhash;; *) echo ${1#lib};; esac; }
ver() { case $1 in curl) echo 8.11.0;; zstd) echo 1.5.7;; blosc) echo 1.21.6;; z) echo 1.4;; jpeg) echo 2.1.5.1;; lz4) echo 1.9.4;; xxhash) echo 0.8.3;; bearssl) echo 0.6;; crypto) echo 3.0.0;; *) echo 1.0;; esac; }
mode=; var=; out=; st=0; mods=
for a; do
    case $a in
    --version) echo 0.29.2; exit 0;;
    --cflags|--cflags-only-I|--cflags-only-other|--libs|--libs-only-l|--libs-only-L|--libs-only-other|--modversion|--exists) mode=$a;;
    --variable=*) mode=--variable; var=${a#--variable=};;
    --*) ;;
    *[\<\>=]*|[0-9]*) ;;   # (a version condition: every version here is the one there is)
    *)  l=$(lib $a)
        [ -f $X/lib/lib$l.a ] || { echo "Package $a was not found in the pkg-config search path." >&2; st=1; continue; }
        mods="$mods $l";;
    esac
done
[ $st = 0 ] || exit 1
for l in $mods; do
    case $mode in
    --libs|--libs-only-l) out="$out -l$l";;
    --modversion) ver $l;;
    --variable) case $var in prefix) echo $X;; includedir) echo $X/include;; libdir) echo $X/lib;; pcfiledir) echo $X/lib/pkgconfig;; *) echo;; esac;;
    esac
done
[ -n "$mods" ] || exit 0
case $mode in
--cflags|--cflags-only-I) echo "-I$X/include";;
--libs) echo "-L$X/lib$out";;
--libs-only-L) echo "-L$X/lib";;
--libs-only-l) echo "${out# }";;
--cflags-only-other|--libs-only-other) echo;;
esac
exit 0
XEOF
chmod 755 $R/usr/bin/pkg-config
# bash: GNU bash, built by mcc from its source (rootfs/mkbash.sh); not ours (GPL v3). /bin/sh stays mbox's sh.
if [ -f $D/linux-x64/bash/bash ]; then
    cp $D/linux-x64/bash/bash $R/usr/bin/bash
fi
# curl: the command-line tool of the libcurl in ext, built by mcc from its source (rootfs/mkcurl.sh); not ours.
if [ -f $D/linux-x64/curl/curl ]; then
    cp $D/linux-x64/curl/curl $R/usr/bin/curl
fi
# git: built by mcc from its source (rootfs/mkgit.sh); not ours. /usr/bin/git, /usr/libexec/git-core, /usr/share/git-core, /etc/gitconfig
if [ -x $D/linux-x64/git/usr/bin/git ]; then
    (cd $D/linux-x64/git && tar cf - usr etc) | (cd $R && tar xf -)
fi
# ssh: Dropbear, built by mcc from its source (rootfs/mkssh.sh); not ours. Keys only; no key is in the image.
if [ -f $D/linux-x64/ssh/dropbearmulti ]; then
    cp $D/linux-x64/ssh/dropbearmulti $R/usr/dropbearmulti
    for a in dropbear dbclient ssh dropbearkey; do   # (scp is mbox's own)
        ln -s ../dropbearmulti $R/usr/bin/$a
    done
    cat > $R/usr/bin/start-ssh <<'XEOF'
#!/bin/sh
# start-ssh [PORT]: start the ssh server (Dropbear) for the user this runs as (root, in a container), by key
# only, and return.
#   who may log in: the public keys in $PUBLIC_KEY, $SSH_PUBLIC_KEY or $AUTHORIZED_KEYS (one a line, as the
#       platform that starts the container passes them) are added to ~/.ssh/authorized_keys, which may also
#       be mounted or written beforehand. Without any key there, nothing is started.
#   the host's keys: those in /etc/dropbear (DROPBEAR_DIR) if it holds any (mount it to keep one identity
#       over restarts); otherwise an ed25519 key is made there now. The image carries none.
#   SSH_PORT: the port (default 22). The server's messages go to /tmp/dropbear.log.
port=${1:-${SSH_PORT:-22}}
home=${HOME:-/root}
dir=${DROPBEAR_DIR:-/etc/dropbear}
umask 077
mkdir -p $home/.ssh $dir || exit 1
for k in "$PUBLIC_KEY" "$SSH_PUBLIC_KEY" "$AUTHORIZED_KEYS"; do
    [ -n "$k" ] || continue
    printf '%s\n' "$k" | while read -r line; do
        [ -n "$line" ] || continue
        grep -q -x -F -e "$line" $home/.ssh/authorized_keys 2>/dev/null || printf '%s\n' "$line" >> $home/.ssh/authorized_keys
    done
done
if ! grep -q '^[a-z]' $home/.ssh/authorized_keys 2>/dev/null; then
    echo "start-ssh: no public key (PUBLIC_KEY, or $home/.ssh/authorized_keys): not started" >&2
    exit 1
fi
chmod 700 $home/.ssh; chmod 600 $home/.ssh/authorized_keys
if ! ls $dir/dropbear_*_host_key >/dev/null 2>&1; then
    dropbearkey -t ed25519 -f $dir/dropbear_ed25519_host_key >/dev/null 2>&1 || { echo "start-ssh: cannot make a host key in $dir" >&2; exit 1; }
fi
keys=
for f in $dir/dropbear_*_host_key; do keys="$keys -r $f"; done
umask 022   # (077 was for the keys: the sessions' files are made as usual)
# -s: no passwords (there are none in this build anyway)   -E: messages to standard error, not syslog
# -e: sessions get this environment, the container's as its platform set it (RunPod's RUNPOD_*, CUDA_VISIBLE_DEVICES,
#     PATH, ...), also for a command (ssh HOST CMD), which reads no profile
dropbear -e -s -E -p "$port" -P /tmp/dropbear.pid $keys 2>> /tmp/dropbear.log
XEOF
    chmod 755 $R/usr/bin/start-ssh
fi
ln -s usr/bin $R/bin
ln -s usr/bin $R/sbin
# the programs other scripts built: their interpreter is the image's loader; in a static image there is none
for f in $R/usr/bin/bash $R/usr/bin/curl $R/usr/dropbearmulti $(find $R/usr/bin $R/usr/libexec -type f -name 'git*' 2>/dev/null); do
    [ -f $f ] || continue
    if [ -z "$STATIC" ]; then
        $MCC elf interp $f $LOADER || true   # (status 1: no ELF program with an interpreter: a script, or linked statically)
    elif $MCC elf interp $f > /dev/null; then
        echo "mkhostfs: STATIC=$STATIC, and ${f#$R} is linked dynamically (build it with STATIC=1 too)" >&2; exit 1
    fi
done

# the C library, the third-party libraries, the CUDA headers
cp -R $D/linux-x64/include $R/usr/linux-x64/include
cp $D/linux-x64/lib/crt1.o $D/linux-x64/lib/libc.a $R/usr/linux-x64/lib/
if [ -z "$STATIC" ]; then
    mkdir -p $R/usr/lib
    cp $D/linux-x64/lib/libc.so $R/usr/lib/libc.so
    ln -s libc.so $R/usr/lib/ld-mcc-x86_64.so.1
    ln -s ../../lib/libc.so $R/usr/linux-x64/lib/libc.so
    ln -s usr/lib $R/lib
fi
if [ -d $D/linux-x64/ext/lib ]; then
    mkdir -p $R/usr/linux-x64/ext/lib
    cp -R $D/linux-x64/ext/include $R/usr/linux-x64/ext/include
    cp $D/linux-x64/ext/lib/*.a $R/usr/linux-x64/ext/lib/
fi
if [ -d $D/cuda/include ]; then
    mkdir -p $R/usr/cuda
    cp -R $D/cuda/include $R/usr/cuda/include
fi
# the CUDA run time (cuda/mkcuda.sh), as the libcudart.a that a Makefile written for NVIDIA's toolkit links
if [ -f $D/linux-x64/cuda/lib/libmcuda.a ]; then
    mkdir -p $R/usr/cuda/lib64
    cp $D/linux-x64/cuda/lib/libcudart.a $D/linux-x64/cuda/lib/libcublasLt.a $D/linux-x64/cuda/lib/libstdc++.a $R/usr/cuda/lib64/
fi

echo "$REV" > $R/usr/VERSION
# root logs in to bash when it is here (line editing, history), to mbox's sh otherwise
LOGINSH=/bin/sh; [ -f $R/usr/bin/bash ] && LOGINSH=/usr/bin/bash
printf 'root:x:0:0:root:/root:%s\n' $LOGINSH > $R/etc/passwd
printf '/bin/sh\n%s\n' $LOGINSH | uniq > $R/etc/shells
# what a login shell (an ssh session) reads: the container's own environment as its platform set it for process 1 (saved by
# start-container into /etc/container.env: RunPod's RUNPOD_*, CUDA_VISIBLE_DEVICES, ...), then PATH, HOME, TERM, a prompt
cat > $R/etc/profile <<'XEOF'
# /etc/profile (mkhostfs.sh): read by login shells
[ -r /etc/container.env ] && . /etc/container.env
PATH=/usr/local/bin:/usr/bin; HOME=${HOME:-/root}; TERM=${TERM:-xterm}
[ "$TERM" = dumb ] || [ -n "$PS1" ] || PS1='\u@\h:\w\$ '
export PATH HOME TERM
[ -n "$BASH_VERSION" ] && [ -r /etc/bash.bashrc ] && . /etc/bash.bashrc
XEOF
printf '# /etc/bash.bashrc (mkhostfs.sh)\nPS1="\\u@\\h:\\w\\$ "\nHISTFILE=${HOME:-/root}/.bash_history\n' > $R/etc/bash.bashrc
# an interactive bash that is no login shell (RunPod's web terminal and its proxied ssh run /bin/bash) reads ~/.bashrc only
printf '# ~/.bashrc (mkhostfs.sh)\n[ -r /etc/bash.bashrc ] && . /etc/bash.bashrc\n' > $R/root/.bashrc
# start-container: the image's default command. With a terminal (docker run -it) it is a login shell. Without one (a pod on a
# GPU cloud: RunPod, ...) it saves the environment the platform gave for login shells, starts ssh when a public key was given
# (start-ssh: PUBLIC_KEY, SSH_PUBLIC_KEY or AUTHORIZED_KEYS) and stays up until the container is stopped.
cat > $R/usr/bin/start-container <<'XEOF'
#!/bin/sh
# start-container (mkhostfs.sh): a login shell on a terminal; otherwise ssh (when a key is given) and stay up
if [ -t 0 ]; then exec $(awk -F: '$1 == "root" { print $7 }' /etc/passwd) -l; fi
umask 022
# the environment for ssh sessions, as shell assignments; never the keys themselves
env | while IFS= read -r kv; do
    k=${kv%%=*}; v=${kv#*=}
    case $k in ''|*[!A-Za-z0-9_]*|PUBLIC_KEY|SSH_PUBLIC_KEY|AUTHORIZED_KEYS|HOME|PWD|OLDPWD|SHLVL|TERM|_) continue;; esac
    printf "export %s='%s'\n" "$k" "$(printf %s "$v" | sed "s/'/'\\\\''/g")"
done > /etc/container.env
chmod 600 /etc/container.env
echo "start-container: $(date) $(cat /usr/VERSION 2>/dev/null)"
if [ -x /usr/bin/start-ssh ]; then start-ssh && echo "start-container: ssh on ${SSH_PORT:-22}"; fi
[ -x /usr/bin/gpuinfo ] && gpuinfo -L 2>&1
# stay up: process 1 (init) waits for this and passes a stop signal on to it
while :; do sleep 3600; done
XEOF
chmod 755 $R/usr/bin/start-container
printf 'root:x:0:\n' > $R/etc/group
printf '127.0.0.1 localhost\n' > $R/etc/hosts
CA=${CACERTS-}
if [ -z "$CA" ]; then
    for f in /etc/ssl/certs/ca-certificates.crt /etc/ssl/cert.pem; do
        if [ -z "$CA" ] && [ -f $f ]; then CA=$f; fi
    done
fi
if [ -n "$CA" ] && [ "$CA" != none ]; then
    grep -q 'BEGIN CERTIFICATE' "$CA" || { echo "mkhostfs: $CA: no PEM certificates in it" >&2; exit 1; }
    mkdir -p $R/etc/ssl/certs
    cp "$CA" $R/etc/ssl/certs/ca-certificates.crt
    chmod 644 $R/etc/ssl/certs/ca-certificates.crt
    ln -s certs/ca-certificates.crt $R/etc/ssl/cert.pem
    echo "hostfs: certificate authorities: $CA ($(grep -c 'BEGIN CERTIFICATE' "$CA") certificates, sha256 $(sha256sum < "$CA" | cut -c1-64))"
else
    echo "hostfs: no certificate authorities (CACERTS): HTTPS will not verify anything"
fi
chmod 1777 $R/tmp
chmod 700 $R/root

tar -cf $OUT/hostfs.tar --owner=0 --group=0 --mtime=@$EPOCH -C $R .
cat > $OUT/Dockerfile <<'XEOF'
# docker build -t mcc-hostfs .        (or, without this file: docker import hostfs.tar mcc-hostfs)
FROM scratch
ADD hostfs.tar /
ENV PATH=/usr/local/bin:/usr/bin HOME=/root
WORKDIR /root
ENTRYPOINT ["/usr/bin/init"]
CMD ["/usr/bin/start-container"]
XEOF
rm -rf $T
echo "hostfs: $OUT/hostfs.tar ($(wc -c < $OUT/hostfs.tar) bytes, $(tar -tf $OUT/hostfs.tar | wc -l) members)"
if [ -f $D/linux-x64/ssh/dropbearmulti ]; then
    echo "hostfs: with ssh (Dropbear: dropbear, dbclient, start-ssh; scp is mbox's)"
else
    echo "hostfs: WITHOUT ssh: no server, no client in this image (Dropbear's source is not under build/ext, so rootfs/mkssh.sh did not build it: README, \"ssh\"; SSH=1 makes this an error)"
fi
