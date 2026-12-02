/* launch parameters that name the row as the argument does: for each instance they are read again with the row's
   value, and what is then a constant (the same at every launch of the instance) is a fact of its kernel */
typedef struct { short nch, nbo; int buf; } cvs;
constexpr cvs CONV[4] = {{1, 4, 512}, {2, 8, 512}, {1, 4, 512}, {3, 2, 1024}};
constexpr unsigned shm(cvs s) { return s.nch > 1 ? 2 * s.buf + 128 : s.buf + 128; }
__global__ void __launch_bounds__(256, 2) conv_s(const cvs s [[mcc::static]], float *out, int n)
{
    int i = blockIdx.y * s.nbo + threadIdx.x;
    if (i < n) out[i] = (float)s.nch;
}
__global__ void __launch_bounds__(256, 2) conv_t(const cvs s [[mcc::static]], float *out, int n)
{
    if ((int)threadIdx.x < n) out[threadIdx.x] = (float)s.nbo;
}
void run(float *out, int n, int nt, int j)
{
    /* grid (?, nbo, 1), block (256, 1, 1), shared bytes by the row */
    conv_s<<<dim3(nt, CONV[j].nbo), 256, CONV[j].nch > 1 ? 2 * CONV[j].buf + 128 : CONV[j].buf + 128>>>(CONV[j], out, n);
    /* the block by the row, the shared bytes through a constexpr function; a second site of row 3 that agrees in the
       block only */
    conv_t<<<nt, 32 * CONV[j].nbo, shm(CONV[j])>>>(CONV[j], out, n);
    conv_t<<<nt, 64, 8>>>(CONV[3], out, n);
}
