/* An inline-assembly operand whose constraint is a register ("r", "l", "f", "d") is a register in the PTX even when its value
   is a constant, as nvcc has it: mma's block scales take only registers, and ptxas refused "mma ... 2139062143, {0, 0}, ..."
   ("Arguments mismatch for instruction 'mma'"). An immediate constraint ("n") stays a number. */
__global__ void k_mma(float *out)
{
    float c[4] = {0, 0, 0, 0};
    unsigned a[4], b[2];
    for (int k = 0; k < 4; k++) a[k] = threadIdx.x * (k + 3u);
    for (int k = 0; k < 2; k++) b[k] = threadIdx.x ^ (k + 7u);
    asm volatile("mma.sync.aligned.m16n8k64.row.col.kind::mxf4.block_scale.scale_vec::2X.f32.e2m1.e2m1.f32.ue8m0 "
                 "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3}, %10, {%12, %13}, %11, {%14, %15};\n"
                 : "+f"(c[0]), "+f"(c[1]), "+f"(c[2]), "+f"(c[3])
                 : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(0x7f7f7f7fu), "r"(0x7f7f7f7fu), "n"(0), "n"(0),
                   "n"(0), "n"(0));
    out[threadIdx.x] = c[0] + c[1] + c[2] + c[3];
}

__global__ void k_add(int *out, long long *o2, float *o3)
{
    int x;
    long long y;
    float z;
    asm("add.s32 %0, %1, %2;" : "=r"(x) : "r"(5), "r"((int)threadIdx.x));
    asm("add.s64 %0, %1, %2;" : "=l"(y) : "l"(7LL), "l"((long long)threadIdx.x));
    asm("add.f32 %0, %1, %2;" : "=f"(z) : "f"(1.5f), "f"((float)threadIdx.x));
    out[threadIdx.x] = x;
    o2[threadIdx.x] = y;
    o3[threadIdx.x] = z;
}
