/* the spike's kernels: c = a + b, and one that does nothing (launch cost) */
extern "C" __global__ void vadd(const float *a, const float *b, float *c, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n)
        c[i] = a[i] + b[i];
}
extern "C" __global__ void empty(int *p) { if (p) p[0] = 1; }
