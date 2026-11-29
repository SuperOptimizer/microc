// kv: a loop that reloads two values from the frame every time round (volatile
// makes ptxas keep them there): what pass "promote" looks for.
extern "C" __global__ void kv(const float *in, float *out, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    volatile float v = in[i] * 0.5f, u = in[i] + 3.0f;
    float acc = 0.0f;
    unsigned h = (unsigned)i * 2654435761u;
    int m = 200 + (i & 15);
#pragma unroll 1
    for (int j = 0; j < m; j++) {
        h = (h ^ (h >> 13)) * 0x5bd1e995u + (unsigned)j;
        acc = acc * 0.999f + v * (float)(h & 255) + u;
    }
    out[i] = acc;
}
