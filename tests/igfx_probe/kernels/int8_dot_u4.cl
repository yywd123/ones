#define N 4096u
#define K 256u
#define K4 (K / 4u)
#define S8(x) ((((int)((x) & 255u)) ^ 128) - 128)
__kernel __attribute__((intel_reqd_sub_group_size(32)))
void int8_dot_u4(__global const uint *A, __global const uint *B,
                 __global int *C)
{
    uint gid = (uint)get_group_id(0) * 32u + (uint)get_local_id(0);
    uint base = gid * K4;
    int sum = 0;
#pragma unroll 1
    for (uint j = 0; j < K4; j += 4u) {
        for (uint u = 0; u < 4u; u++) {
            uint a = A[base + j + u];
            uint b = B[base + j + u];
            sum += S8(a) * S8(b);
            sum += S8(a >> 8) * S8(b >> 8);
            sum += S8(a >> 16) * S8(b >> 16);
            sum += S8(a >> 24) * S8(b >> 24);
        }
    }
    C[gid] = sum;
}
