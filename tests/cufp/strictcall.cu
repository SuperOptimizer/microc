/* cufp.sh: a device function that asks for IEEE arithmetic keeps it when a kernel compiled with every liberty
   calls it: its select must not become min.f32 in the kernel (put in line there it would), while the one
   beside it that asks for nothing, host code as well, does. */
__attribute__((optimize("no-fast-math"))) __device__ float sm(float x, float y) { return x < y ? x : y; }
__host__ __device__ float fm(float x, float y) { return x < y ? x : y; }
__global__ void qs(float *a, float *b, int n) {
    int i = threadIdx.x;
    if (i < n) a[i] = sm(a[i], b[i]);
}
__global__ void qf(float *a, float *b, int n) {
    int i = threadIdx.x;
    if (i < n) a[i] = fm(a[i], b[i]);
}
