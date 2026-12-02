/* cufp.sh: what a device function's floating-point bits (Func.fp) let ptx.c write. k takes the smaller and the
   larger of two numbers by a select; h does the same and is host code as well. With -DKSTRICT k asks for IEEE
   arithmetic for itself, and no option takes that away. */
#ifdef KSTRICT
__attribute__((optimize("no-fast-math")))
#endif
__global__ void k(float *a, float *b, int n) {
    int i = threadIdx.x;
    if (i < n) { float x = a[i], y = b[i]; a[i] = x < y ? x : y; b[i] = x > y ? x : y; }
}
__host__ __device__ float h(float x, float y) { return x < y ? x : y; }
__global__ void g(float *a, float *b, int n) {
    int i = threadIdx.x;
    if (i < n) a[i] = h(a[i], b[i]);
}
