#define N 256u
__kernel __attribute__((reqd_work_group_size(256,1,1)))
__attribute__((intel_reqd_sub_group_size(32)))
void sgemm_slm(__global const float *A, __global const float *B,
               __global float *C)
{
    __local float As[32][33];
    __local float Bs[32][33];
    uint lid = (uint)get_local_id(0);
    uint tx = lid & 15u;
    uint ty = lid >> 4;
    uint g = (uint)get_group_id(0);
    uint by = g >> 3;
    uint bx = g & 7u;
    uint lrow = lid >> 3;
    uint lcol4 = (lid & 7u) * 4u;
    float c00 = 0.0f, c01 = 0.0f, c10 = 0.0f, c11 = 0.0f;
    for (uint k0 = 0; k0 < N; k0 += 32u) {
        float4 a4 = *(__global const float4 *)(A + (by * 32u + lrow) * N + k0 + lcol4);
        float4 b4 = *(__global const float4 *)(B + (k0 + lrow) * N + bx * 32u + lcol4);
        As[lrow][lcol4 + 0u] = a4.x;
        As[lrow][lcol4 + 1u] = a4.y;
        As[lrow][lcol4 + 2u] = a4.z;
        As[lrow][lcol4 + 3u] = a4.w;
        Bs[lrow][lcol4 + 0u] = b4.x;
        Bs[lrow][lcol4 + 1u] = b4.y;
        Bs[lrow][lcol4 + 2u] = b4.z;
        Bs[lrow][lcol4 + 3u] = b4.w;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint k = 0; k < 32u; k++) {
            float a0 = As[ty * 2u][k];
            float a1 = As[ty * 2u + 1u][k];
            float b0 = Bs[k][tx * 2u];
            float b1 = Bs[k][tx * 2u + 1u];
            c00 += a0 * b0;
            c01 += a0 * b1;
            c10 += a1 * b0;
            c11 += a1 * b1;
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    uint row = by * 32u + ty * 2u;
    uint col = bx * 32u + tx * 2u;
    C[row * N + col] = c00;
    C[row * N + col + 1u] = c01;
    C[(row + 1u) * N + col] = c10;
    C[(row + 1u) * N + col + 1u] = c11;
}
