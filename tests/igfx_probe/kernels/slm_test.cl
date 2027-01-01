__kernel __attribute__((reqd_work_group_size(256,1,1)))
__attribute__((intel_reqd_sub_group_size(32)))
void slm_test(__global const int *a, __global int *b)
{
    __local int tmp[256];
    uint lid = (uint)get_local_id(0);
    tmp[lid] = a[lid];
    barrier(CLK_LOCAL_MEM_FENCE);
    b[lid] = tmp[(lid + 1u) & 255u];
}
