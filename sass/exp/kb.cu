extern "C" __global__ void kb(const float *in, float *out, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    float x = in[i], acc = 0.0f;
    unsigned h = (unsigned)i * 2654435761u;
    volatile float sp[4];
    sp[0] = x; sp[1] = 1.0f; sp[2] = 2.0f; sp[3] = 3.0f;
    int m = 24 + (i & 7);
#pragma unroll 1
    for (int j = 0; j < m; j++) {
        x = x * 1.0001f + 0.5f;
        if (x > 100.0f) x = x * 0.25f - 3.0f;
        h = (h ^ (h >> 13)) * 0x5bd1e995u + (unsigned)j;
        acc += rsqrtf(fabsf(x) + 1.0f);
        sp[j & 3] = acc;
        acc += sp[(j + 1) & 3] * 0.5f;
    }
    out[i] = x + acc + (float)(h & 0xffff);
}
