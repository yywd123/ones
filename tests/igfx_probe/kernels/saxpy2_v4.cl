__kernel void saxpy2_v4(__global const float4 *x, __global float4 *y)
{
    size_t i = get_global_id(0);
    float4 a = x[i];
    float4 b = y[i];
    float4 r;
    r.x = 2.0f * a.x + b.x;
    r.y = 2.0f * a.y + b.y;
    r.z = 2.0f * a.z + b.z;
    r.w = 2.0f * a.w + b.w;
    y[i] = r;
}
