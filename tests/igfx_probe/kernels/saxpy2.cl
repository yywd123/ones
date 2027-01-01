__kernel void saxpy2(__global const float *x, __global float *y)
{
    size_t i = get_global_id(0);
    y[i] = 2.0f * x[i] + y[i];
}
