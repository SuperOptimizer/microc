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
extern "C" __global__ void k_vec(float *out, const float *in, int k)
{
    int t = threadIdx.x;
    const float *p = in + k;
    out[t] = p[4 * t] + p[4 * t + 1] + p[4 * t + 2] + p[4 * t + 3];
}

/* REMARK k_clean - */
extern "C" __global__ void k_clean(float *out, const float *in)
{
    int t = threadIdx.x + blockIdx.x * blockDim.x;
    out[t] = in[t] * 2.0f;
}
