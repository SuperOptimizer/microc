/* tests/perf.sh: device code; each kernel has one slower access pattern -Rperf must name */

/* REMARK k_uncoal uncoalesced */
extern "C" __global__ void k_uncoal(float *out, const float *in)
{
    int t = threadIdx.x + blockIdx.x * blockDim.x;
    out[t] = in[t * 32];
}

/* REMARK k_bank bank-conflict */
extern "C" __global__ void k_bank(float *out, const float *in)
{
    __shared__ float tile[32 * 32];
    int t = threadIdx.x;
    tile[t] = in[t];
    __syncthreads();
    out[t] = tile[t * 32];
}

/* REMARK k_vec no-vector-width */
extern "C" __global__ void k_vec(float *out, const float *in, int k, int n)
{
    int t = threadIdx.x, i;
    float s = 0;
    for (i = 0; i < n; i++) {
        const float *p = in + k + i * 1024;
        s += p[4 * t] * p[4 * t + 1] - p[4 * t + 2] * p[4 * t + 3];
    }
    out[t] = s;
}

/* REMARK k_clean - */
extern "C" __global__ void k_clean(float *out, const float *in)
{
    int t = threadIdx.x + blockIdx.x * blockDim.x;
    out[t] = in[t] * 2.0f;
}

/* REMARK k_fp64 fp64 */
extern "C" __global__ void k_fp64(float *out, const float *in)
{
    int t = threadIdx.x;
    out[t] = (float)((double)in[t] * 1.5 + 0.25);
}

/* REMARK k_idiv int-div */
extern "C" __global__ void k_idiv(int *out, const int *in, int d)
{
    int t = threadIdx.x;
    out[t] = in[t] / d;
}

/* REMARK k_divg divergent-branch */
extern "C" __global__ void k_divg(float *out, const float *in, int n)
{
    int t = threadIdx.x, i, j;
    float s = 0;
    for (i = 0; i < n; i++) {
        if (in[i * 256 + t] > 0) {
            for (j = 0; j < n; j++)
                s += in[j] * in[j + i];
        } else {
            s -= in[i];
        }
    }
    out[t] = s;
}

/* REMARK k_atom atomic-same-address */
extern "C" __global__ void k_atom(int *cnt, const int *in, int n)
{
    int t = threadIdx.x, i;
    for (i = 0; i < n; i++)
        atomicAdd(cnt, in[i * 256 + t]);
}

/* REMARK k_ldyn local-array-dynamic */
extern "C" __global__ void k_ldyn(float *out, const float *in, const int *ix, int n)
{
    float a[16];
    int t = threadIdx.x, i;
    for (i = 0; i < 16; i++)
        a[i] = in[i * n + t];
    out[t] = a[ix[t] & 15];
}

/* REMARK k_mma no-mma */
extern "C" __global__ void k_mma(float *c, const float *a, const float *b, int n)
{
    int t = threadIdx.x, k;
    float c0 = 0, c1 = 0, c2 = 0, c3 = 0;
    for (k = 0; k < n; k++) {
        float x = a[t * n + k];
        c0 += x * b[k * 4];
        c1 += x * b[k * 4 + 1];
        c2 += x * b[k * 4 + 2];
        c3 += x * b[k * 4 + 3];
    }
    c[t * 4] = c0, c[t * 4 + 1] = c1, c[t * 4 + 2] = c2, c[t * 4 + 3] = c3;
}

/* REMARK k_cpa no-cp-async */
extern "C" __global__ void k_cpa(float *out, const float *in, int n)
{
    __shared__ float s[256];
    int t = threadIdx.x, i;
    float acc = 0;
    for (i = 0; i < n; i++) {
        s[t] = in[i * 256 + t];
        __syncthreads();
        acc += s[(t + 1) & 255];
        __syncthreads();
    }
    out[t] = acc;
}

/* REMARK k_smem occupancy-smem */
extern "C" __global__ void __launch_bounds__(256) k_smem(float *out, const float *in)
{
    __shared__ float big[12288];
    int t = threadIdx.x, i;
    for (i = 0; i < 48; i++)
        big[i * 256 + t] = in[i * 256 + t];
    __syncthreads();
    out[t] = big[(t * 7) % 12288];
}
