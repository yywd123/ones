__kernel void saxpy2_gs8(__global const float4 *x, __global float4 *y)
{
    size_t base = (size_t)get_group_id(0) * 256u + (size_t)get_local_id(0);
    for (uint k = 0; k < 8u; k++) {
        size_t i = base + (size_t)k * 32u;
        float4 a = x[i];
        float4 b = y[i];
        float4 r;
        r.x = 2.0f * a.x + b.x;
        r.y = 2.0f * a.y + b.y;
        r.z = 2.0f * a.z + b.z;
        r.w = 2.0f * a.w + b.w;
        y[i] = r;
    }
}
