#!/bin/sh
# microbuild's tests: a small workspace built in a temporary directory. usage: tests/run.sh path/to/microbuild [cc]
set -u
MB=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
HERE=$(cd "$(dirname "$0")" && pwd)
CC=${2:-${MCC:-cc}}
T=$(mktemp -d "${TMPDIR:-/tmp}/mbtest.XXXXXX")
trap 'rm -rf "$T"' EXIT
export MICROBUILD_ROOT="$T/ws" MICROBUILD_CACHE="$T/cache"
unset MICROBUILD_JOBS MICROBUILD_NICE
fails=0
ok() { echo "ok   $1"; }
bad() { echo "FAIL $1"; fails=$((fails + 1)); }
mb() { "$MB" "$@" > "$T/out" 2>&1; }
ran() { grep -o '[0-9]* run' "$T/out" | cut -d' ' -f1; }

mkdir -p "$T/ws/src" "$T/ws/sub"
cd "$T/ws"
printf 'int f(void);\n' > src/f.h
printf '#include "f.h"\nint f(void) { return 41; }\n' > src/f.c
printf '#include <stdio.h>\n#include "f.h"\nint main(void) { printf("%%d\\n", f() + 1); return 0; }\n' > src/main.c
printf 'skip\n' > src/.hidden.c
case $(basename "$CC") in mcc*) AR='["$cc", "ar", "$out", "$objs"]' ;; *) AR='["ar", "rcD", "$out", "$objs"]' ;; esac
cat > BUILD <<EOF
CC = "$CC"
c_library(name = "f", cc = CC, srcs = glob(["src/*.c"], exclude = ["src/main.c"]), copts = ["-O2", "-MMD"], ar = $AR)
c_binary(name = "app", cc = CC, srcs = ["src/main.c"], deps = [":f"], copts = ["-O2", "-MMD"])
gen(name = "abc", outs = ["abc.txt"], cmd = "printf abc > \$(OUT)")
gen(name = "envcheck", outs = ["env.txt"], cmd = "echo \"[\${MB_SECRET:-}][\$X]\" > \$(OUT)", env = {"X": "1"})
test(name = "t", cmd = [":app"])
filegroup(name = "default", srcs = [":app", ":abc", ":envcheck"])
EOF

mb && [ "$(build/app)" = 42 ] && ok "build" || { bad "build"; cat "$T/out"; }
[ -f "$T/cache/cas/ba/7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad.zst" ] && ok "sha256 (the CAS name of abc)" || bad "sha256"
[ ! -f build/src/.hidden.o ] && ok "glob skips dotfiles" || bad "glob skips dotfiles"
MB_SECRET=x mb && [ "$(cat build/env.txt)" = "[][1]" ] && ok "clean env plus declared env" || bad "env: $(cat build/env.txt)"
mb && [ "$(ran)" = 0 ] && ok "no-op" || bad "no-op ran $(ran)"
touch src/f.c src/f.h && mb && [ "$(ran)" = 0 ] && ok "touch: content unchanged, nothing runs" || bad "touch ran $(ran)"
printf 'int f(void); /* x */\n' > src/f.h && mb && [ "$(ran)" = 2 ] && ok "a header edit reruns its includers; ar and link stay cached (same objects)" || bad "header edit ran $(ran)"
printf 'int f(void);\n' > src/f.h && mb && [ "$(ran)" = 0 ] && ok "revert: from the cache" || bad "revert ran $(ran)"
cp build/app "$T/app1" && rm -rf build && mb && cmp -s build/app "$T/app1" && [ "$(ran)" = 0 ] && ok "warm: outputs restored byte-identical" || bad "warm"
printf 'garbage' > build/app && mb && cmp -s build/app "$T/app1" && ok "a damaged output is restored" || bad "damaged output"
mb test :t && grep -q passed "$T/out" && ok "test passes" || bad "test"
mb test :t && grep -q "passed (cached)" "$T/out" && ok "a passing test is cached" || bad "test cache"
printf 'int f(void) { return syntax error; }\n' > src/f.c && ! mb && [ ! -f build/src/f.o ] && ok "a failed compile leaves no output" || bad "failure"
printf '#include "f.h"\nint f(void) { return 41; }\n' > src/f.c && mb && [ "$(ran)" = 0 ] && ok "fixed: from the cache" || bad "after fix ran $(ran)"
[ -z "$("$MB" -n 2>/dev/null)" ] && ok "-n: up to date prints nothing" || bad "-n up to date"
cp src/f.h "$T/f.h" && printf 'int f(void); /* y */\n' > src/f.h
out=$("$MB" -n 2>/dev/null); f0=$(cksum < build/src/f.o)
echo "$out" | grep -q -- "-c src/f.c" && echo "$out" | grep -q -- "-o build/app" && ok "-n: a header edit shows the compiles and what depends on them" || bad "-n header: $out"
[ "$(cksum < build/src/f.o)" = "$f0" ] && mb && [ "$(ran)" = 2 ] && ok "-n changed nothing" || bad "-n changed something"
cp "$T/f.h" src/f.h
"$MB" query --actions :app | grep -q -- "-c src/main.c -o build/src/main.o" && ok "query --actions" || bad "query"

rm -f build/libf.a build/app && mb build/libf.a && [ -f build/libf.a ] && [ ! -f build/app ] && ok "an output path as a target builds only it" || bad "output target"
printf 'gen(name = "stamp", outs = ["stamp.txt"], cmd = "echo %%s > $(OUT)" %% cksum(glob(["src/*.c", "src/*.h"])))\n' >> BUILD
"$MB" :stamp > "$T/out" 2>&1; want=$(LC_ALL=C sh -c 'cat src/*.c src/*.h' | cksum | cut -d' ' -f1)
[ "$(cat build/stamp.txt 2>/dev/null)" = "$want" ] && ok "cksum(): POSIX cksum of the concatenation" || { bad "cksum $(cat build/sub/stamp.txt) != $want"; cat "$T/out"; }
printf 'gen(name = "ap", outs = ["ap.txt"], cmd = "echo " + abspath("src/../sub/x") + " " + abspath("/a/./b") + " > $(OUT)")\n' >> BUILD
"$MB" :ap > "$T/out" 2>&1; [ "$(cat build/ap.txt 2>/dev/null)" = "$T/ws/sub/x /a/b" ] && ok "abspath()" || { bad "abspath: $(cat build/ap.txt)"; cat "$T/out"; }
printf ' v9 \n' > ver.txt; printf 'gen(name = "rf", outs = ["rf.txt"], cmd = "echo [" + readfile("ver.txt") + "][" + readfile("nope", "d") + "] > $(OUT)")\n' >> BUILD
"$MB" :rf > "$T/out" 2>&1; [ "$(cat build/rf.txt 2>/dev/null)" = "[ v9][d]" ] && ok "readfile()" || { bad "readfile: $(cat build/rf.txt)"; cat "$T/out"; }
printf '# pins\nmicrocuda\thttps://example.invalid/microcuda  0123456789abcdef0123456789abcdef01234567   cuda # x\n\n  sassy https://example.invalid/sassy 89abcdef0123456789abcdef0123456789abcdef sass\r\n' > deps.lock
want=$(sed 's/#.*//' deps.lock | tr '\t' ' ' | tr -s ' ' | sed 's/^ //;s/ $//' | grep -v '^$' | sha256sum | cut -d' ' -f1)
[ "$("$MB" lock hash)" = "$want" ] && ok "lock hash: mkdeps.sh's normalisation" || bad "lock hash $("$MB" lock hash) != $want"
# the remote cache: one cache uploads, a fresh one gets everything from the remote
FAKE="sh $HERE/fakeremote.sh"
rm -rf build && MICROBUILD_CACHE="$T/c1" MICROBUILD_REMOTE="$FAKE" FAKEREMOTE_DIR="$T/remote" MICROBUILD_REMOTE_UPLOAD=1 mb && grep -q "records uploaded" "$T/out" && ok "remote: uploaded" || { bad "remote upload"; cat "$T/out"; }
cp build/app "$T/app2"; rm -rf build
MICROBUILD_CACHE="$T/c2" MICROBUILD_REMOTE="$FAKE" FAKEREMOTE_DIR="$T/remote" mb && grep -q "from the remote cache" "$T/out" && cmp -s build/app "$T/app2" && ok "remote: a fresh cache builds from the remote, byte-identical" || { bad "remote fetch"; cat "$T/out"; }
MICROBUILD_CACHE="$T/c2" mb && [ "$(ran)" = 0 ] && ok "remote: then local" || bad "remote then local ran $(ran)"
rm -rf build "$T/c3" && MICROBUILD_CACHE="$T/c3" MICROBUILD_REMOTE="false" mb && [ "$(build/app)" = 42 ] && ok "remote: a failing remote is a miss" || bad "failing remote"

# out_dirs: a script's whole tree, cached file by file, restored whole, an input to its consumers
mkdir -p "$T/od" && cd "$T/od" && git init -q . 2>/dev/null; printf 'v1\n' > in.txt
cat > BUILD <<'EOF2'
gen(name = "tree", srcs = ["in.txt"], out_dirs = ["inst"], cmd = "mkdir -p $(OUT_DIR)/inst/bin $(OUT_DIR)/inst/lib && cp in.txt $(OUT_DIR)/inst/lib/a && printf '#!/bin/sh\\necho hi\\n' > $(OUT_DIR)/inst/bin/t && chmod +x $(OUT_DIR)/inst/bin/t && ln -s ../lib/a $(OUT_DIR)/inst/bin/l")
gen(name = "use", srcs = [":tree"], outs = ["n.txt"], cmd = "cat build/inst/lib/a build/inst/bin/l > $(OUT)")
filegroup(name = "default", srcs = [":use"])
EOF2
ODR="MICROBUILD_ROOT=$T/od"
mbo() { MICROBUILD_ROOT="$T/od" "$MB" "$@" > "$T/out" 2>&1; }
mbo && [ "$(cat build/n.txt)" = "v1
v1" ] && [ -x build/inst/bin/t ] && [ -L build/inst/bin/l ] && ok "out_dirs: tree built, consumer ran after it" || { bad "out_dirs build"; cat "$T/out"; }
mbo && [ "$(ran)" = 0 ] && ok "out_dirs: no-op" || bad "out_dirs no-op ran $(ran)"
echo junk > build/inst/lib/x; rm build/inst/bin/t; mbo && [ "$(ran)" = 0 ] && [ -x build/inst/bin/t ] && [ ! -e build/inst/lib/x ] && ok "out_dirs: a damaged tree is restored whole" || { bad "out_dirs restore ran $(ran)"; ls -R build/inst; }
rm -rf build && mbo && [ "$(ran)" = 0 ] && [ "$(cat build/n.txt)" = "v1
v1" ] && ok "out_dirs: restored from the cache" || bad "out_dirs cache ran $(ran)"
printf 'v2\n' > in.txt && mbo && [ "$(ran)" = 2 ] && grep -q v2 build/n.txt && ok "out_dirs: an input edit reruns the tree and its consumer" || bad "out_dirs edit ran $(ran)"
cat >> BUILD <<'EOF2'
gen(name = "inner", srcs = [":tree"], out_dirs = ["inst/lib/sub"], cmd = "mkdir -p $(OUT_DIR)/inst/lib/sub && cp build/inst/lib/a $(OUT_DIR)/inst/lib/sub/b")
filegroup(name = "both", srcs = [":use", ":inner"])
EOF2
mbo :both && [ -f build/inst/lib/sub/b ] && mbo :both && [ "$(ran)" = 0 ] && ok "out_dirs: nested in another, no-op" || bad "nested ran $(ran)"
rm build/inst/bin/t && mbo :both && [ "$(ran)" = 0 ] && [ -f build/inst/lib/sub/b ] && [ -x build/inst/bin/t ] && ok "out_dirs: the outer tree restored, the inner one kept" || { bad "nested restore"; cat "$T/out"; }
cat >> BUILD <<'EOF2'
gen(name = "maybe", out_dirs = ["notmade"], outs = ["m.txt"], cmd = "echo > $(OUT)")
EOF2
mbo :maybe && [ ! -e build/notmade ] && mkdir build/notmade && mbo :maybe && [ "$(ran)" = 0 ] && [ ! -e build/notmade ] && ok "out_dirs: one the command did not make is absent, and kept so" || bad "absent out_dir ran $(ran)"
printf 'v3\n' > in.txt && MICROBUILD_ROOT="$T/od" "$MB" -n > "$T/out" 2>&1; grep -q 'cp in.txt' "$T/out" && ! grep -q v3 build/inst/lib/a && ok "out_dirs: -n" || bad "out_dirs -n"
cd "$T/ws"

# rootfs_image: a builder's tar, then an OCI layout of it (zstd layer, the lock hash in the manifest); reproducible
mkdir -p "$T/rf" && cd "$T/rf" && git init -q . && mkdir -p tree/etc && echo hi > tree/etc/motd && printf 'a x 1 p\n' > deps.lock
cat > BUILD <<'EOF2'
rootfs_image(name = "img", srcs = glob(["tree/**"]), lock = "deps.lock",
             cmd = "tar --sort=name --mtime=@$SOURCE_DATE_EPOCH --owner=0 --group=0 --numeric-owner -cf $(TAR) -C tree .")
EOF2
mbr() { MICROBUILD_ROOT="$T/rf" MICROBUILD_CACHE="$T/rfcache$1" "$MB" :img > "$T/out" 2>&1; }
if tar --version 2>/dev/null | grep -q GNU; then
  mbr 1 && [ -f build/img.oci/oci-layout ] && [ -L build/img.oci/img.tar.zst ] && ok "rootfs_image: tar and OCI layout" || { bad "rootfs_image"; cat "$T/out"; }
  m=$(sed 's/.*"digest":"sha256:\([0-9a-f]*\)".*/\1/' build/img.oci/index.json)
  grep -q "org.superoptimizer.lock\":\"sha256:$("$MB" lock hash deps.lock)" build/img.oci/blobs/sha256/$m && ok "rootfs_image: the manifest carries the lock hash" || bad "rootfs_image lock annotation"
  if command -v zstd > /dev/null; then zstd -dcq < build/img.oci/img.tar.zst | cmp -s - build/img.tar && ok "rootfs_image: the layer is the tar" || bad "rootfs_image layer"; fi
  cp build/img.oci/index.json "$T/idx1"; rm -rf build; mbr 2 && cmp -s "$T/idx1" build/img.oci/index.json && ok "rootfs_image: the same image from an empty cache" || bad "rootfs_image not reproducible"
  mbr 2 && [ "$(ran)" = 0 ] && ok "rootfs_image: no-op" || bad "rootfs_image no-op ran $(ran)"
fi
cd "$T/ws"

# gpu_kernel: .cu to PTX (cc's --ptx-out) to a cubin per arch (here stand-ins for mcc and ptxas: the wiring)
mkdir -p "$T/gk" && cd "$T/gk" && git init -q . && echo 'kernel' > k.cu
printf '#!/bin/sh\nfor a; do case $a in --ptx-out=*) p=${a#--ptx-out=};; --cuda-arch=*) A=${a#--cuda-arch=};; esac; done\nwhile [ $# -gt 1 ]; do [ "$1" = -o ] && o=$2; shift; done\necho "ptx $A" > $p; echo obj > $o\n' > fakecc
printf '#!/bin/sh\n(echo "$1"; cat "$2") > "$4"\n' > fakeptxas; chmod +x fakecc fakeptxas
cat > BUILD <<EOF2
gpu_kernel(name = "k", srcs = ["k.cu"], cc = "$T/gk/fakecc", archs = ["1200a", "1030a"], sass = "ptxas", ptxas = "$T/gk/fakeptxas")
EOF2
mbg() { MICROBUILD_ROOT="$T/gk" "$MB" "$@" > "$T/out" 2>&1; }
mbg :k && [ "$(cat build/k.1200a.cubin)" = "-arch=sm_120a
ptx 1200a" ] && [ "$(cat build/k.1030a.cubin)" = "-arch=sm_103a
ptx 1030a" ] && ok "gpu_kernel: a cubin per arch, through the PTX" || { bad "gpu_kernel"; cat "$T/out"; }
mbg :k && [ "$(ran)" = 0 ] && ok "gpu_kernel: no-op" || bad "gpu_kernel no-op ran $(ran)"
cd "$T/ws"

# install: outputs (a file, an out_dir tree with a link) copied outside the workspace, strip_prefix kept off
mkdir -p "$T/in" && cd "$T/in" && git init -q . && echo v1 > a.txt
cat > BUILD <<EOF2
gen(name = "f", srcs = ["a.txt"], outs = ["stage/bin/a"], cmd = "cp a.txt \$(OUT) && chmod +x \$(OUT)")
gen(name = "t", out_dirs = ["stage/lib"], cmd = "mkdir -p \$(OUT_DIR)/stage/lib && echo L > \$(OUT_DIR)/stage/lib/x && ln -s x \$(OUT_DIR)/stage/lib/y")
install(name = "inst", srcs = [":f", ":t"], dest = "$T/dest", strip_prefix = "build/stage")
EOF2
mbi() { MICROBUILD_ROOT="$T/in" "$MB" "$@" > "$T/out" 2>&1; }
mbi :inst && [ -x "$T/dest/bin/a" ] && [ "$(cat "$T/dest/lib/x")" = L ] && [ "$(readlink "$T/dest/lib/y")" = x ] && grep -q "$T/dest/lib/y" build/.mb/install/inst.list && ok "install: files and trees to dest, links kept" || { bad "install"; cat "$T/out"; ls -R "$T/dest"; }
echo v2 > a.txt && mbi :inst && [ "$(cat "$T/dest/bin/a")" = v2 ] && ok "install: reinstalls what changed" || bad "install v2"
cd "$T/ws"

# remote_exec: a miss of both caches run by $MICROBUILD_EXEC (here: exec-spec under another cache, as on another
# machine), its result then a remote hit; a failing remote test shows its log
mkdir -p "$T/rx/sub" && cd "$T/rx" && git init -q . && echo in1 > sub/in.txt
cat > BUILD <<'EOF2'
gen(name = "g", srcs = ["sub/in.txt"], outs = ["g.txt"], cmd = "pwd > $(OUT); cat sub/in.txt >> $(OUT)", remote_exec = True)
test(name = "bad", cmd = ["sh", "-c", "echo remote-said-no; exit 3"], remote_exec = True)
EOF2
cat > "$T/rx-exec" <<EOF2
#!/bin/sh
MICROBUILD_CACHE="$T/rx-worker" MICROBUILD_REMOTE_UPLOAD=1 "$MB" exec-spec "\$1"
EOF2
chmod +x "$T/rx-exec"
mbx() { MICROBUILD_ROOT="$T/rx" MICROBUILD_CACHE="$T/rx-client$1" MICROBUILD_REMOTE="sh $HERE/fakeremote.sh" FAKEREMOTE_DIR="$T/rx-remote" MICROBUILD_REMOTE_REQUEST=1 MICROBUILD_EXEC="${MICROBUILD_EXEC:-$T/rx-exec}" "$MB" $2 > "$T/out" 2>&1; }
mbx 1 :g && grep -q mbexec build/g.txt && grep -q in1 build/g.txt && ok "remote_exec: ran on the worker, output fetched" || { bad "remote_exec"; cat "$T/out"; cat build/g.txt; }
rm -rf build && mbx 2 :g && grep -q mbexec build/g.txt && grep -q "1 from the remote cache" "$T/out" && ok "remote_exec: then a plain remote hit" || { bad "remote_exec hit"; cat "$T/out"; }
mbx 1 "test :bad"; grep -q remote-said-no "$T/out" && ! grep -q "passed" "$T/out" && ok "remote_exec: a failing remote test shows its log" || { bad "remote_exec failing test"; cat "$T/out"; }
cat >> BUILD <<'EOF2'
gen(name = "cwdkeyed", outs = ["c.txt"], cmd = ["sh", "-c", "pwd > $0", "build/c.txt", "-g"], remote_exec = True)
gen(name = "noexec", outs = ["n.txt"], cmd = "pwd > $(OUT)", remote_exec = True)
EOF2
mbx 3 :cwdkeyed && ! grep -q mbexec build/c.txt && grep -q "running it here" "$T/out" && ok "remote_exec: a spec whose key the worker cannot recompute is refused, run here" || { bad "remote_exec refusal"; cat "$T/out"; }
MICROBUILD_EXEC=false mbx 3 :noexec; grep -q "running it here" "$T/out" && [ -f build/n.txt ] && ! grep -q mbexec build/n.txt && ok "remote_exec: no worker, run here" || { bad "remote_exec no worker"; cat "$T/out"; }
cat >> BUILD <<'EOF2'
gen(name = "plain", outs = ["p.txt"], cmd = "echo p > $(OUT)")
EOF2
nk=$(ls "$T/rx-remote/key" | wc -l); mbx 4 :plain && [ "$(ls "$T/rx-remote/key" | wc -l)" = "$nk" ] && ok "remote: a request-only client uploads no results" || bad "request-only client uploaded"
cd "$T/ws"

[ $fails = 0 ] && echo "all passed" || echo "$fails failed"
[ $fails = 0 ]
