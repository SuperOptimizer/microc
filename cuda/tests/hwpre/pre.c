/* __mcuda_precompile on the card (mcudahw): a module made while the program runs (a JIT's) is compiled into the caches by
   parts, here both parts in this process, into an empty MCUDA_CACHE; the parts together take every kernel once, the cache
   then holds them, __mcuda_load loads them, and the launches run. Prints SKIP without a GPU. */
#include <cuda_runtime.h>
#include <mcuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>

static const char ptx[] =
    ".version 7.0\n.target sm_80\n.address_size 64\n\n"
    ".visible .entry addone(.param .u64 p)\n{\n\t.reg .b32 %r<2>;\n\t.reg .b64 %rd<4>;\n\t.reg .f32 %f<3>;\n"
    "\tld.param.u64 %rd1, [p];\n\tcvta.to.global.u64 %rd2, %rd1;\n\tmov.u32 %r1, %tid.x;\n\tmul.wide.u32 %rd3, %r1, 4;\n"
    "\tadd.s64 %rd2, %rd2, %rd3;\n\tld.global.f32 %f1, [%rd2];\n\tadd.f32 %f2, %f1, 0f3F800000;\n\tst.global.f32 [%rd2], %f2;\n\tret;\n}\n\n"
    ".visible .entry twice(.param .u64 p)\n{\n\t.reg .b32 %r<2>;\n\t.reg .b64 %rd<4>;\n\t.reg .f32 %f<3>;\n"
    "\tld.param.u64 %rd1, [p];\n\tcvta.to.global.u64 %rd2, %rd1;\n\tmov.u32 %r1, %tid.x;\n\tmul.wide.u32 %rd3, %r1, 4;\n"
    "\tadd.s64 %rd2, %rd2, %rd3;\n\tld.global.f32 %f1, [%rd2];\n\tadd.f32 %f2, %f1, %f1;\n\tst.global.f32 [%rd2], %f2;\n\tret;\n}\n";

/* a kernel with a 4 KB frame (a local array indexed by the thread: kept in local memory), as mcc writes one; never launched */
static const char ptx2[] =
    ".version 7.0\n.target sm_80\n.address_size 64\n\n"
    ".visible .entry deep(.param .u64 p)\n{\n\t.local .align 4 .b8 __local_depot0[4096];\n\t.reg .b32 %r<3>;\n\t.reg .b64 %rd<6>;\n\t.reg .f32 %f<3>;\n"
    "\tmov.u64 %rd4, __local_depot0;\n\tld.param.u64 %rd1, [p];\n\tcvta.to.global.u64 %rd2, %rd1;\n\tmov.u32 %r1, %tid.x;\n\tmul.wide.u32 %rd3, %r1, 4;\n"
    "\tadd.s64 %rd2, %rd2, %rd3;\n\tld.global.f32 %f1, [%rd2];\n\tand.b32 %r2, %r1, 1023;\n\tmul.wide.u32 %rd5, %r2, 4;\n\tadd.s64 %rd4, %rd4, %rd5;\n"
    "\tst.local.f32 [%rd4], %f1;\n\tld.local.f32 %f2, [%rd4+4];\n\tst.global.f32 [%rd2], %f2;\n\tret;\n}\n";

static int files(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int n = 0;
    if (!d)
        return 0;
    while ((e = readdir(d)) != 0)
        n += e->d_name[0] != '.';
    closedir(d);
    return n;
}

int main(void)
{
    int nd = 0, a, b;
    char dir[] = "/tmp/hwpreXXXXXX";
    float h[64], *d;
    unsigned grid[3] = {1, 1, 1}, block[3] = {64, 1, 1};
    void *args[1];
    static struct __mcuda_module m = {ptx, 0, "hwpre", 0};
    if (cudaGetDeviceCount(&nd) != cudaSuccess || nd < 1) {
        printf("SKIP no GPU\n");
        return 0;
    }
    if (!mkdtemp(dir))
        return 1;
    setenv("MCUDA_CACHE", dir, 1);
    a = __mcuda_precompile(&m, 0, 2);
    b = __mcuda_precompile(&m, 1, 2);
    if (a != 1 || b != 1 || __mcuda_precompile(&m, 2, 2) != -1) {
        printf("FAIL parts %d %d\n", a, b);
        return 1;
    }
    if (files(dir) < 2) {
        printf("FAIL the cache holds %d files\n", files(dir));
        return 1;
    }
    { /* __mcuda_load: both loaded ahead of their launches; a name the module lacks is not counted */
        static const char *const names[3] = {"addone", "twice", "nothing"};
        if ((a = __mcuda_load(&m, names, 3)) != 2) {
            printf("FAIL __mcuda_load: %d loaded\n", a);
            return 1;
        }
    }
    { /* a compiler's knob (PX_*, SASS_*) is in the cache's key: with one set, the kernels are made anew under keys
         of their own; unset again, the plain ones are found */
        int n0 = files(dir), p0 = __mcuda_precompile_pending(&m), p1, p2, p3;
        setenv("PX_HWPRE_KNOB", "1", 1);
        p1 = __mcuda_precompile_pending(&m);
        __mcuda_precompile(&m, 0, 1);
        p2 = __mcuda_precompile_pending(&m);
        unsetenv("PX_HWPRE_KNOB");
        p3 = __mcuda_precompile_pending(&m);
        if (p0 != 0 || p1 != 2 || p2 != 0 || p3 != 0 || files(dir) <= n0) {
            printf("FAIL knob in the key: pending %d, with it %d, %d made, %d without; files %d -> %d\n", p0, p1, p2, p3, n0, files(dir));
            return 1;
        }
    }
    { /* __mcuda_local_bytes: a thread's frame - none for addone, the 4 KB array's for deep; -1 for a name the module lacks */
        static struct __mcuda_module m2 = {ptx2, 0, "hwpre2", 0};
        int l0 = __mcuda_local_bytes(&m, "addone"), l1 = __mcuda_local_bytes(&m2, "deep"), l2 = __mcuda_local_bytes(&m, "nothing");
        if (l0 != 0 || l1 < 4096 || l2 != -1) {
            printf("FAIL __mcuda_local_bytes: addone %d, deep %d, nothing %d\n", l0, l1, l2);
            return 1;
        }
    }
    for (a = 0; a < 64; a++)
        h[a] = (float)a;
    cudaMalloc((void **)&d, sizeof h);
    cudaMemcpy(d, h, sizeof h, cudaMemcpyHostToDevice);
    args[0] = &d;
    if (__mcuda_launch(&m, "addone", grid, block, 0, 0, args) || __mcuda_launch(&m, "twice", grid, block, 0, 0, args)) {
        printf("FAIL launch\n");
        return 1;
    }
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    for (a = 0; a < 64; a++)
        if (h[a] != 2.0f * (a + 1)) {
            printf("FAIL h[%d] = %g\n", a, h[a]);
            return 1;
        }
    printf("ok\n");
    return 0;
}
