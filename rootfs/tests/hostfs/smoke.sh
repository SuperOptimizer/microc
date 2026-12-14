# smoke.sh: run inside the root file system of rootfs/mkhostfs.sh, as process 1's command (rootfs/tests/hostfs.sh does that),
# in a writable directory that holds src.tar (mcc's sources). Each check prints "ok NAME" or "FAIL NAME".
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
check() { n=$1; shift; if "$@" >$n.log 2>&1; then ok $n; else bad $n; sed 's/^/    /' $n.log | head -5; fi; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }

# the shell is the child of init, which is process 1
is init-pid1 "$(tr '\0' ' ' < /proc/1/cmdline | cut -d' ' -f1)" /usr/bin/init
is uid "$(id -u)" 0
is whoami "$(whoami)" root
is uname "$(uname -sm)" "Linux x86_64"
# gpuinfo carries the image's revision (each image's is a different file: rootfs/tests/hostfs/gpukill.md)
is gpuinfo-rev "$(gpuinfo -V)" "gpuinfo $(cat /usr/VERSION)"

# every name in /usr/bin leads somewhere
n=0; broken=
for f in /usr/bin/*; do
    n=$((n + 1))
    [ -x $f ] || broken="$broken $f"
done
is bin-links "$broken" ""
[ $n -gt 70 ] && ok bin-count || bad "bin-count: $n"

# the tools
mkdir -p t/sub && cd t
seq 1 1000 > nums
is seq-wc "$(wc -l < nums | tr -d ' ')" 1000
is awk-sum "$(awk '{s += $1} END {print s}' nums)" 500500
is sed-grep "$(sed -n 's/^9\(9\)9$/x\1/p' nums | grep -c x9)" 1
is sort-uniq "$(printf 'b\na\nb\n' | sort | uniq -c | tr -s ' ' | tr '\n' ,)" " 1 a, 2 b,"
is find "$(find . -name nums -type f | wc -l | tr -d ' ')" 1
is sha1 "$(printf abc | sha1sum | cut -d' ' -f1)" a9993e364706816aba3e25717850c26c9cd0d89d
is sha256 "$(printf abc | sha256sum | cut -d' ' -f1)" ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
gzip -c nums > nums.gz && gunzip -c nums.gz | cmp -s - nums && ok gzip || bad gzip
ln -s ../nums sub/link && cp nums sub/copy && chmod 640 sub/copy
tar -cf a.tar nums sub && mkdir x && tar -xf a.tar -C x && cmp -s x/sub/copy nums && [ "$(readlink x/sub/link)" = ../nums ] &&
    [ "$(tar -tf a.tar | wc -l | tr -d ' ')" = 4 ] && ok tar || bad tar
is expr-bc "$(expr 6 \* 7) $(echo '2^10' | bc)" "42 1024"
cd ..

# the compiler: a program, one with threads and the math library, the binutils and make
cat > hello.c <<'EOF'
#include <stdio.h>
int main(int argc, char **argv) { printf("hello from %s, %d args\n", argv[0], argc - 1); return 0; }
EOF
check cc-hello cc -o hello hello.c
is run-hello "$(./hello a b)" "hello from ./hello, 2 args"
check gcc-c23 gcc -std=c23 -O3 -march=native -g -Wall -o hello23 hello.c
is run-hello23 "$(./hello23)" "hello from ./hello23, 0 args"
# by the names in /bin too (a link to usr/bin: the compiler still finds its headers and library)
check bin-mcc /bin/mcc -o hellob hello.c
check bin-cc /bin/cc -o hellob hello.c
is run-hellob "$(./hellob)" "hello from ./hellob, 0 args"
# dlopen: a real loader in a static program; a library that is not there fails with a reason
cat > dl.c <<'EOF'
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    void *h = dlopen("libnothere.so.9", RTLD_NOW), *self = dlopen("libc.so.6", RTLD_NOW);
    const char *e = dlerror();
    size_t (*len)(const char *) = self ? (size_t (*)(const char *))dlsym(self, "strlen") : 0;
    printf("%s %s %d\n", h ? "opened" : "refused", e && strstr(e, "libnothere.so.9") ? "named" : "silent", len ? (int)len("four") : -1);
    return 0;
}
EOF
check cc-dl cc -o dl dl.c
is run-dl "$(./dl)" "refused named 4"
cat > thr.c <<'EOF'
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
static _Atomic long sum;
static void *work(void *p) { long i, n = (long)p; for (i = 1; i <= n; i++) sum += i; return 0; }
int main(void)
{
    pthread_t t[8];
    int i;
    for (i = 0; i < 8; i++) pthread_create(&t[i], 0, work, (void *)100000L);
    for (i = 0; i < 8; i++) pthread_join(t[i], 0);
    printf("%ld %.6f\n", (long)sum, sqrt(2.0) * exp(1.0));
    return 0;
}
EOF
check cc-threads cc -O2 -pthread -o thr thr.c -lm -lpthread
is run-threads "$(./thr)" "40000400000 3.844231"
mkdir mk && cat > mk/Makefile <<'EOF'
OBJ = a.o b.o
all: prog
%.o: %.c
	$(CC) -c $< -o $@
lib.a: $(OBJ)
	ar rcs $@ $^
both.o: $(OBJ)
	ld -r -o $@ $^
prog: main.c lib.a both.o
	$(CC) -o $@ main.c lib.a
	nm both.o | grep -c ' T ' > syms
EOF
echo 'int a(void) { return 40; }' > mk/a.c
echo 'int b(void) { return 2; }' > mk/b.c
echo 'int a(void); int b(void); int main(void) { return a() + b(); }' > mk/main.c
check make make -C mk -j4
(cd mk && ./prog; is make-prog "$? $(cat syms)" "42 2")

# the libraries ufsm links, through pkg-config as its Makefile asks for them
if [ -d /usr/linux-x64/ext/lib ]; then
    cat > libs.c <<'EOF'
#include <blosc.h>
#include <curl/curl.h>
#include <jpeglib.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>
#include <zstd.h>
int main(void)
{
    static char in[100000], z[120000], out[100000];
    unsigned long zn = sizeof z, on = sizeof out;
    size_t n;
    int i, good = 0;
    for (i = 0; i < (int)sizeof in; i++) in[i] = (char)(i * i >> 3);
    compress((unsigned char *)z, &zn, (unsigned char *)in, sizeof in);
    uncompress((unsigned char *)out, &on, (unsigned char *)z, zn);
    good += on == sizeof in && !memcmp(in, out, sizeof in);
    n = ZSTD_compress(z, sizeof z, in, sizeof in, 3);
    good += ZSTD_decompress(out, sizeof out, z, n) == sizeof in && !memcmp(in, out, sizeof in);
    blosc_init();
    i = blosc_compress(5, 1, 4, sizeof in, in, z, sizeof z);
    good += blosc_decompress(z, out, sizeof out) == (int)sizeof in && !memcmp(in, out, sizeof in) && i > 0;
    good += curl_version_info(CURLVERSION_NOW)->version_num >= 0x080000;
    good += EVP_sha256() != 0;
    { struct jpeg_error_mgr e; good += jpeg_std_error(&e) == &e; }
    printf("libs %d\n", good);
    return 0;
}
EOF
    check cc-libs cc -D_GNU_SOURCE $(pkg-config --cflags libcurl libzstd blosc zlib libcrypto) -o libs libs.c \
        $(pkg-config --libs libcurl libzstd blosc zlib libcrypto) -ljpeg -lm -lpthread
    is run-libs "$(./libs)" "libs 6"
fi

# a CUDA unit compiles (device code to PTX inside the object)
if [ -d /usr/cuda/include ]; then
    cat > k.cu <<'EOF'
__global__ void scale(float *p, int n, float f) { int i = blockIdx.x * blockDim.x + threadIdx.x; if (i < n) p[i] *= f; }
extern "C" void run(float *p, int n) { scale<<<(n + 255) / 256, 256>>>(p, n, 2.0f); }
EOF
    check nvcc nvcc -O3 -arch=sm_86 -c k.cu -o k.o
    nm k.o | grep -q ' T ' && ok nvcc-object || bad nvcc-object
    # and runs, on the CPU run time (mcuda), linked as a Makefile written for NVIDIA's toolkit links
    if [ -f /usr/cuda/lib64/libcudart.a ]; then
        cat > kmain.c <<'EOF'
#include <cuda_runtime.h>
#include <stdio.h>
void run(float *p, int n);
int main(void)
{
    static float h[1000];
    float *d;
    int i, good = 0;
    for (i = 0; i < 1000; i++) h[i] = (float)i;
    if (cudaMalloc((void **)&d, sizeof h) != cudaSuccess) return 1;
    cudaMemcpy(d, h, sizeof h, cudaMemcpyHostToDevice);
    run(d, 1000);
    if (cudaDeviceSynchronize() != cudaSuccess) return 2;
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    for (i = 0; i < 1000; i++) good += h[i] == (float)(2 * i);
    printf("kernel %d\n", good);
    return 0;
}
EOF
        check cuda-link gcc -I/usr/cuda/include -o kmain kmain.c k.o -L/usr/cuda/lib64 -lcudart -lcublasLt -lstdc++ -lm -lpthread
        is cuda-run "$(./kmain)" "kernel 1000"
        # A driver that is there and does not load is not a machine without one: the CPU's run time is used,
        # with one line that says why; MCUDA_BACKEND=gpu makes it the end; MCUDA_BACKEND=cpu does not ask.
        # A driver that is not there: the CPU's run time and not a word.
        echo "this is not a library" > broken.so
        is cuda-broken-driver-runs "$(MCUDA_LIBCUDA=$PWD/broken.so ./kmain 2> fb.err)" "kernel 1000"
        is cuda-broken-driver-said "$(grep -c 'broken.so.*cannot be loaded.*not a shared object.*CPU run time.*MCUDA_BACKEND' fb.err) of $(grep -c . fb.err)" "1 of 1"
        is cuda-broken-driver-gpu "$(MCUDA_BACKEND=gpu MCUDA_LIBCUDA=$PWD/broken.so ./kmain 2> fbg.err; echo "status $?"; grep -c 'cannot be loaded' fbg.err)" "status 1
1"
        is cuda-broken-driver-cpu "$(MCUDA_BACKEND=cpu MCUDA_LIBCUDA=$PWD/broken.so ./kmain 2>&1)" "kernel 1000"
        is cuda-no-driver-quiet "$(MCUDA_LIBCUDA=/nowhere/libcuda.so.1 ./kmain 2>&1)" "kernel 1000"
        # a shared object that imports a name our C library has not (rootfs/tests/hostfs.sh makes it with the
        # machine's gcc, when it has one): the line names the symbol, and dlcheck tells it beforehand
        if [ -f /work/stub/libcuda.so.1 ]; then
            is cuda-undefined-runs "$(MCUDA_LIBCUDA=/work/stub/libcuda.so.1 ./kmain 2> un.err)" "kernel 1000"
            is cuda-undefined-said "$(grep -c 'undefined symbol: name_the_table_lacks (/work/stub/libcuda.so.1 wants it).*CPU run time' un.err) of $(grep -c . un.err)" "1 of 1"
            is cuda-undefined-gpu "$(MCUDA_BACKEND=gpu MCUDA_LIBCUDA=/work/stub/libcuda.so.1 ./kmain > /dev/null 2>&1; echo $?)" "1"
            is dlcheck-stub "$(dlcheck /work/stub/libcuda.so.1 > dlc.out 2>&1; echo "status $?"; grep -c '^    name_the_table_lacks$' dlc.out; grep -c 'strong: 1 undefined, 1 that' dlc.out)" "status 1
1
1"
        else
            echo "(no /work/stub/libcuda.so.1: the undefined-symbol checks are left out)"
        fi
    fi
fi

# bash (rootfs/mkbash.sh), when the image has it: -c, and a script with what ufsm's test runner leans on (arrays, associative arrays,
# [[ ]], process substitution, mapfile, namerefs, pipefail, here-strings)
if [ -x /usr/bin/bash ]; then
    is bash-c "$(bash -c 'echo $((6 * 7))')" 42
    cat > b.sh <<'XEOF'
set -euo pipefail
a=(x y z); declare -A m=([k]=v); [[ ${#a[@]} == 3 && ${m[k]} == v ]] && echo -n A
mapfile -t L < <(printf '1\n2\n3\n'); echo -n ${#L[@]}
s=hello; echo -n "${s^^}${s//l/L}"
f() { local -n r=$1; r=N; }; f out; echo -n $out
read -r h <<< "here"; echo -n $h
echo "$(false | true; echo $?)"
XEOF
    is bash-script "$(bash b.sh 2>&1)" "A3HELLOheLLoNhere1"
fi

# the image has our shared C library, which is the loader too, and its programs are linked against it (not one made with
# STATIC=1): what mcc links is dynamic unless told otherwise, a shared object and a program built here find each other,
# dlopen works, a static program still links and runs, and the static mbox is there for the day libc.so is not
if [ -f /usr/lib/libc.so ]; then
    echo 'int main(void) { return 0; }' > ddef.c
    check dyn-default mcc -o ddef ddef.c
    is dyn-default-interp "$(mcc elf interp ddef)" /usr/lib/ld-mcc-x86_64.so.1
    is dyn-tools-interp "$(mcc elf interp /usr/mbox) $(mcc elf interp /usr/mcc)" "/usr/lib/ld-mcc-x86_64.so.1 /usr/lib/ld-mcc-x86_64.so.1"
    is rescue-static "$(mcc elf interp /usr/bin/mbox.static; echo $?)" 1
    is rescue-runs "$(/usr/bin/mbox.static sh -c 'echo a | /usr/bin/mbox.static tr a b; /usr/bin/mbox.static ls /usr/lib/libc.so')" "b
/usr/lib/libc.so"
    cat > dso.c <<'XEOF'
#include <stdio.h>
__thread int dso_tls = 5;
int dso_fn(int x) { printf("dso %d\n", x + dso_tls); return x * 2; }
XEOF
    cat > dmain.c <<'XEOF'
#include <dlfcn.h>
#include <stdio.h>
int dso_fn(int);
int main(void)
{
    void *h = dlopen("./libdso2.so", RTLD_NOW);
    int (*f)(int) = h ? (int (*)(int))dlsym(h, "dso_fn") : 0;
    printf("%d %d\n", dso_fn(1), f ? f(2) : -1);
    return 0;
}
XEOF
    check dyn-shared mcc -fPIC -shared -o libdso.so dso.c
    cp libdso.so libdso2.so
    check dyn-link mcc -dynamic -o dmain dmain.c -L. -ldso -Wl,-rpath,'$ORIGIN'
    is dyn-run "$(./dmain 2>&1 | tr '\n' ' ')" "dso 6 dso 7 2 4 "
    check dyn-pie mcc -fPIC -pie -o dpie dmain.c -L. -ldso -Wl,-rpath,'$ORIGIN'
    is dyn-pie-run "$(./dpie 2>&1 | tr '\n' ' ')" "dso 6 dso 7 2 4 "
    is dyn-loader-list "$(/usr/lib/ld-mcc-x86_64.so.1 --list ./dmain | sed 's/ =>.*//' | tr -d '\t' | tr '\n' ' ')" "libdso.so libc.so "
    is dyn-tools "$(/usr/lib/ld-mcc-x86_64.so.1 --list /usr/mbox | sed 's/ =>.*//' | tr -d '\t' | tr '\n' ' ')" "libc.so "
    check dyn-static mcc -static -o dstatic dmain.c dso.c
    is dyn-static-run "$(./dstatic 2>&1 | head -1)" "dso 6"
else
    echo 'int main(void) { return 0; }' > nodyn.c
    is no-libc-so "$(mcc -dynamic -o nodyn nodyn.c 2>&1 | grep -q 'libc.so' && echo said; [ -f nodyn ] && echo linked)" said
fi

# the compiler builds itself here, to the bytes of the one that is installed
if [ -f src.tar ]; then
    tar -xf src.tar
    # (with the floating-point flags rootfs/mkhostfs.sh built it with: -ffast-math unless FPFLAGS said otherwise there)
    check self-build mcc ${FPFLAGS--ffast-math} -o mcc2 src/*.c
    cmp -s mcc2 /usr/mcc && ok self-identical || bad self-identical
fi
echo "== done =="
