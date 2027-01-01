#define N 256u
__kernel __attribute__((intel_reqd_sub_group_size(32))) void sgemm_tile4x4(__global const float *A, __global const float *B,
                            __global float *C)
{
    uint t = (uint)get_local_id(0);
    uint g = (uint)get_group_id(0);
    uint ty = g >> 4;
    uint tx = g & 15u;
    uint rbase = ty * 32u + (t >> 2) * 4u;
    uint cbase = tx * 16u + (t & 3u) * 4u;
    float4 r0 = (float4)(0.0f), r1 = (float4)(0.0f);
    float4 r2 = (float4)(0.0f), r3 = (float4)(0.0f);
    for (uint k = 0; k < N; k++) {
        float a0 = A[(rbase + 0u) * N + k];
        float a1 = A[(rbase + 1u) * N + k];
        float a2 = A[(rbase + 2u) * N + k];
        float a3 = A[(rbase + 3u) * N + k];
        float4 b = *(__global const float4 *)(B + k * N + cbase);
        r0 += a0 * b;
        r1 += a1 * b;
        r2 += a2 * b;
        r3 += a3 * b;
    }
    *(__global float4 *)(C + (rbase + 0u) * N + cbase) = r0;
    *(__global float4 *)(C + (rbase + 1u) * N + cbase) = r1;
    *(__global float4 *)(C + (rbase + 2u) * N + cbase) = r2;
    *(__global float4 *)(C + (rbase + 3u) * N + cbase) = r3;
}
