#!/bin/sh
# cuarch.sh DIR: device code for each GPU (--cuda-arch / MCUDA_ARCH): the PTX's .target, .version and __CUDA_ARCH__ follow it,
# and an instruction the target lacks (fp8 before sm_89, block-scaled mma off sm_120a, fp4 before sm_100a, ...) is an error of
# the compilation naming the GPU it needs. --cuda-sass=own marks only sm_120's text (the run time's own code is sm_120's).
D=${1:?DIR}; T=build/test/cuarch; mkdir -p $T
pass=0; fail=0
CU="-isystem $D/cudahw/include -include $D/cudahw/include/mcuda_device.h"
[ -f $D/cudahw/include/mcuda_device.h ] || CU="-isystem cuda/devinc -include cuda/devinc/mcuda_device.h"
ok() { pass=$((pass + 1)); }
bad() { echo "FAIL cuarch $*"; fail=$((fail + 1)); }
# what every target from sm_80 has: bf16 mma, ldmatrix, cp.async; and __CUDA_ARCH__ as a value of the code
cat > $T/base.cu <<'EOF'
extern "C" __global__ void k(float *o, const unsigned *x)
{
    __shared__ unsigned s[256];
    unsigned b0, b1, b2, b3, a = (unsigned)__cvta_generic_to_shared(s + threadIdx.x);
    float d0 = 0.f, d1 = 0.f, d2 = 0.f, d3 = 0.f;
    asm volatile("cp.async.ca.shared.global [%0], [%1], 4;" :: "r"(a), "l"(x + threadIdx.x));
    asm volatile("cp.async.wait_all;" ::: "memory");
    __syncthreads();
    asm volatile("ldmatrix.sync.aligned.m8n8.x4.shared.b16 {%0,%1,%2,%3}, [%4];" : "=r"(b0), "=r"(b1), "=r"(b2), "=r"(b3) : "r"(a));
    asm volatile("mma.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};"
                 : "+f"(d0), "+f"(d1), "+f"(d2), "+f"(d3) : "r"(b0), "r"(b1), "r"(b2), "r"(b3), "r"(b0), "r"(b1));
    o[threadIdx.x] = d0 + d1 + d2 + d3 + (float)__CUDA_ARCH__;
}
EOF
cat > $T/fp8.cu <<'EOF'
extern "C" __global__ void k(unsigned *o, const float *x)
{
    unsigned d, a = o[0], b = o[1];
    float d0 = 0.f, d1 = 0.f, d2 = 0.f, d3 = 0.f;
    asm("{ .reg .b16 t; cvt.rn.satfinite.e4m3x2.f32 t, %1, %2; cvt.u32.u16 %0, t; }" : "=r"(d) : "f"(x[0]), "f"(x[1]));
    asm volatile("mma.sync.aligned.m16n8k32.row.col.f32.e4m3.e4m3.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};"
                 : "+f"(d0), "+f"(d1), "+f"(d2), "+f"(d3) : "r"(a), "r"(b), "r"(a), "r"(b), "r"(d), "r"(d));
    o[threadIdx.x] = d + (unsigned)(d0 + d1 + d2 + d3);
}
EOF
cat > $T/mx.cu <<'EOF'
extern "C" __global__ void k(float *o, const unsigned *x)
{
    unsigned a = x[0], b = x[1], s = x[2];
    float d0 = 0.f, d1 = 0.f, d2 = 0.f, d3 = 0.f;
    asm volatile("mma.sync.aligned.m16n8k32.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0 "
                 "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3}, %10, {0, 0}, %11, {0, 0};"
                 : "+f"(d0), "+f"(d1), "+f"(d2), "+f"(d3) : "r"(a), "r"(b), "r"(a), "r"(b), "r"(a), "r"(b), "r"(s), "r"(s));
    o[threadIdx.x] = d0 + d1 + d2 + d3;
}
EOF
cat > $T/fp4.cu <<'EOF'
extern "C" __global__ void k(unsigned *o, const float *x)
{
    unsigned d;
    asm("{ .reg .b8 t; cvt.rn.satfinite.e2m1x2.f32 t, %1, %2; cvt.u32.u8 %0, t; }" : "=r"(d) : "f"(x[0]), "f"(x[1]));
    o[0] = d;
}
EOF
# cc SRC NAME FLAGS...: compile to $T/NAME.ptx; the status
cc() { s=$1 n=$2; shift 2; $D/mcc -mglibc $CU "$@" --ptx-out=$T/$n.ptx -c $T/$s.cu -o $T/$n.o > $T/$n.log 2>&1; }
# header NAME TARGET VERSION ARCH: the text says .target TARGET, .version VERSION, and __CUDA_ARCH__ is ARCH
header() {
    grep -q "^\.target $2\$" $T/$1.ptx && grep -q "^\.version $3\$" $T/$1.ptx || { bad "$1: not .target $2 / .version $3: $(grep '^\.t\|^\.v' $T/$1.ptx | tr '\n' ' ')"; return; }
    # (the arch as a float constant of the sum: 800.0 = 0f44480000 ...)
    grep -q "$4" $T/$1.ptx && ok || bad "$1: __CUDA_ARCH__ is not $4's"
}
for a in "800 sm_80 8.5 0f44480000" "860 sm_86 8.5 0f44570000" "890 sm_89 8.5 0f445E8000" "1200a sm_120a 9.1 0f44960000"; do
    set -- $a
    cc base base$1 --cuda-arch=$1 && header base$1 $2 $3 $4 || bad "base $1: $(head -2 $T/base$1.log)"
done
# MCUDA_ARCH: the GPU when no flag names one, nvcc's spelling too; a flag wins
MCUDA_ARCH=sm_89 cc base env89 && header env89 sm_89 8.5 0f445E8000 || bad "MCUDA_ARCH=sm_89: $(head -2 $T/env89.log)"
MCUDA_ARCH=890 cc base envfl --cuda-arch=860 && header envfl sm_86 8.5 0f44570000 || bad "MCUDA_ARCH with --cuda-arch: $(head -2 $T/envfl.log)"
MCUDA_ARCH=sm_120a cc base env120 && header env120 sm_120a 9.1 0f44960000 || bad "MCUDA_ARCH=sm_120a: $(head -2 $T/env120.log)"
MCUDA_ARCH=bogus cc base envbad && bad "MCUDA_ARCH=bogus compiled" || { grep -q "MCUDA_ARCH=bogus" $T/envbad.log && ok || bad "MCUDA_ARCH=bogus: $(head -1 $T/envbad.log)"; }
# refuse SRC ARCH NEEDS: --cuda-arch=ARCH fails naming NEEDS; accept SRC ARCH: compiles
refuse() { cc $1 r$1$2 --cuda-arch=$2 && bad "$1 at $2 compiled" || { grep -q "needs $3" $T/r$1$2.log && ok || bad "$1 at $2: $(head -1 $T/r$1$2.log)"; }; }
accept() { cc $1 a$1$2 --cuda-arch=$2 && ok || bad "$1 at $2: $(head -2 $T/a$1$2.log)"; }
refuse base 750 "sm_80 or later"
refuse fp8 860 "sm_89 or later"; refuse fp8 800 "sm_89 or later"; accept fp8 890; accept fp8 1200a
refuse mx 890 sm_120a; refuse mx 1200 sm_120a; refuse mx 1000a sm_120a; accept mx 1200a
refuse fp4 890 sm_100a; refuse fp4 860 sm_100a; accept fp4 1200a
# --cuda-sass=own: sm_120's text is marked for the run time's own code, another GPU's goes to the driver's compiler
cc base own120 --cuda-arch=1200a --cuda-sass=own && grep -q "^// sass: own" $T/own120.ptx && ok || bad "--cuda-sass=own sm_120a: not marked $(head -1 $T/own120.log)"
cc base own89 --cuda-arch=890 --cuda-sass=own && ! grep -q "sass: own" $T/own89.ptx && ok || bad "--cuda-sass=own sm_89: marked, or $(head -1 $T/own89.log)"
# a constant offset past 2^30 bytes: added to the base register once, not kept as the address's "+N" as well (addr_sum
# left an out-of-range constant as the offset of a load or store whose base already held it: the access went twice as far)
cat > $T/off30.cu <<'EOF'
extern "C" __global__ void k(float *o, const float *x)
{
    const long i = threadIdx.x;
    const float a = x[i + 272097792l], b = x[i - 272097792l], c = x[i + 4];
    o[i + 272097792l] = a + c;
    o[i - 272097792l] = b;
}
EOF
if cc off30 off30 --cuda-arch=1200a; then
    if grep -qE '\[[^]]*[+-][0-9]{10,}\]' $T/off30.ptx; then
        bad "off30: an offset past 2^30 in an address: $(grep -E '\[[^]]*[+-][0-9]{10,}\]' $T/off30.ptx | head -1)"
    elif [ "$(grep -cE '(add|sub)\.[su]64 .*1088391168;' $T/off30.ptx)" -lt 2 ]; then
        bad "off30: the offsets are not added: $(grep -c 1088391168 $T/off30.ptx) mentions"
    else ok; fi
else bad "off30: $(head -1 $T/off30.log)"; fi
# the same for local memory: a local array's place 2^28 floats on (past 2^30 bytes: summed, not "+N")
cat > $T/loc30.cu <<'EOF'
extern "C" __global__ void k(float *o, const float *x)
{
    float l[8];
    for (int j = 0; j < 8; j++) l[j] = x[threadIdx.x * 8 + j];
    volatile float *q = l;
    q[(1ll << 28) + threadIdx.x] = x[0];
    o[threadIdx.x] = q[(1ll << 28) + 1];
}
EOF
if cc loc30 loc30 --cuda-arch=1200a; then
    if grep -qE '\[[^]]*[+-]([2-9][0-9]{9}|1[1-9][0-9]{8}|10[8-9][0-9]{7}|107[4-9][0-9]{6})\]' $T/loc30.ptx; then
        bad "loc30: an offset past 2^30 in an address: $(grep -E '\[[^]]*[+-][0-9]{10,}\]' $T/loc30.ptx | head -1)"
    elif ! grep -qE 'add\.[su]64 .*1073741828;' $T/loc30.ptx; then
        bad "loc30: the offset 2^30 + 4 is not added"
    else ok; fi
else bad "loc30: $(head -1 $T/loc30.log)"; fi
echo "cuarch: $pass passed, $fail failed"
[ $fail = 0 ]
