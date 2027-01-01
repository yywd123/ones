__kernel void add1(__global int *a, __global int *b)
{
    size_t i = get_global_id(0);
    b[i] = a[i] + 1;
}
