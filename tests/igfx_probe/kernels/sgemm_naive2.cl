#define N 256u
__kernel __attribute__((intel_reqd_sub_group_size(32)))
void sgemm_naive2(__global const float *A, __global const float *B,
                  __global float *C)
{
    uint gid = (uint)get_group_id(0) * 32u + (uint)get_local_id(0);
    uint row = gid / N;
    uint col = gid % N;
    float acc = 0.0f;
    for (uint k = 0; k < N; k++)
        acc += A[row * N + k] * B[k * N + col];
    C[row * N + col] = acc;
}
