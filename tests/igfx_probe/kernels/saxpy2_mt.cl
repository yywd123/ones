#define N 524288u
__kernel __attribute__((reqd_work_group_size(256,1,1)))
__attribute__((intel_reqd_sub_group_size(32)))
void saxpy2_mt(__global const float4 *x, __global float4 *y)
{
    size_t gid = (size_t)get_group_id(0) * 256u + (size_t)get_local_id(0);
    float4 a = x[gid];
    float4 b = y[gid];
    float4 r;
    r.x = 2.0f * a.x + b.x;
    r.y = 2.0f * a.y + b.y;
    r.z = 2.0f * a.z + b.z;
    r.w = 2.0f * a.w + b.w;
    y[gid] = r;
}
