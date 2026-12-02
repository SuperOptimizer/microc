/* [[mcc::static]] in a .cu unit: kernels and device functions made for each value; a launch with a table row at an index
   of the run takes the kernel's name from a table of the rows' instances. */
typedef struct { short ci, co; bool relu; int k[2]; } row;
constexpr row TAB[4] = {{32, 64, true, {3, 3}}, {64, 64, false, {1, 1}}, {32, 64, true, {3, 3}}, {8, 16, false, {5, 7}}};
__global__ void __launch_bounds__(256, 2) conv_s(const row s [[mcc::static]], float *restrict out, const float *in, int n)
{
    static_assert(s.ci % 8 == 0);
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    float t = 0;
    if (i >= n) return;
    #pragma unroll
    for (int a = 0; a < s.k[0] * s.k[1]; a++) t += in[i + a] * (float)s.co;
    out[i] = s.relu && t < 0 ? 0 : t;
}
__device__ int taps(const row s [[mcc::static]]) { return s.k[0] * s.k[1]; }
__global__ void plain(int *p) { p[0] = taps(TAB[3]); }
void run(float *out, const float *in, int n, int j)
{
    conv_s<<<(n + 255) / 256, 256>>>(TAB[1], out, in, n);
    conv_s<<<(n + 255) / 256, 256>>>(TAB[j], out, in, n);
    conv_s<<<4, 256, 64>>>(TAB[3], out, in, n); /* (so only the block is the same at every launch of that row's kernel) */
}
