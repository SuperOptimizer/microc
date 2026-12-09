#include <cuda_runtime.h>
#include <stdio.h>
/* ldmatrix .x1 and .x2, plain and transposed (own SASS: LDSM.16.M88 / .M88.2 / .MT88.2), against what each thread
   must hold: of matrix i (8 x 8 of 16 bits, rows 16 bytes apart in shared memory) register i of thread t has
   row t/4, columns 2(t%4) and 2(t%4)+1; transposed the same of the matrix's transpose */
__global__ void k(const unsigned short *g, unsigned *o) {
    __shared__ __align__(16) unsigned short m[2 * 64];
    int t = threadIdx.x;
    for (int i = t; i < 128; i += 32) m[i] = g[i];
    __syncthreads();
    unsigned a = (unsigned)__cvta_generic_to_shared(&m[(t & 15) * 8]), r0, r1, r2, r3, r4, r5;
    asm volatile("ldmatrix.sync.aligned.m8n8.x2.shared.b16 {%0,%1}, [%2];\n" : "=r"(r0), "=r"(r1) : "r"(a));
    asm volatile("ldmatrix.sync.aligned.m8n8.x2.trans.shared.b16 {%0,%1}, [%2];\n" : "=r"(r2), "=r"(r3) : "r"(a));
    asm volatile("ldmatrix.sync.aligned.m8n8.x1.shared.b16 {%0}, [%1];\n" : "=r"(r4) : "r"(a));
    asm volatile("ldmatrix.sync.aligned.m8n8.x1.trans.shared.b16 {%0}, [%1];\n" : "=r"(r5) : "r"(a));
    o[t * 6 + 0] = r0, o[t * 6 + 1] = r1, o[t * 6 + 2] = r2, o[t * 6 + 3] = r3, o[t * 6 + 4] = r4, o[t * 6 + 5] = r5;
}
int main() {
    unsigned short *g;
    unsigned *o;
    int bad = 0;
    cudaMallocManaged(&g, 128 * sizeof *g);
    cudaMallocManaged(&o, 32 * 6 * sizeof *o);
    for (int i = 0; i < 128; i++) g[i] = (unsigned short)(0x1234 + 0x9e3 * i);
    k<<<1, 32>>>(g, o);
    cudaDeviceSynchronize();
    for (int t = 0; t < 32; t++) {
        int r = t / 4, c = 2 * (t % 4);
        for (int i = 0; i < 2; i++) {
            const unsigned short *M = g + 64 * i;
            unsigned p = M[r * 8 + c] | (unsigned)M[r * 8 + c + 1] << 16, q = M[c * 8 + r] | (unsigned)M[(c + 1) * 8 + r] << 16;
            bad += o[t * 6 + i] != p;
            bad += o[t * 6 + 2 + i] != q;
            if (!i) bad += o[t * 6 + 4] != p, bad += o[t * 6 + 5] != q;
        }
    }
    printf("%d\n", bad);
    return 0;
}
