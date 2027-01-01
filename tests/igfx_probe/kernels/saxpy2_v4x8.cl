__kernel void saxpy2_v4x8(__global const float4 *x, __global float4 *y)
{
    size_t base = get_global_id(0) * 8u;
    for (uint k = 0; k < 8u; k++) {
        float4 a = x[base + k];
        float4 b = y[base + k];
        float4 r;
        r.x = 2.0f * a.x + b.x;
        r.y = 2.0f * a.y + b.y;
        r.z = 2.0f * a.z + b.z;
        r.w = 2.0f * a.w + b.w;
        y[base + k] = r;
    }
}
