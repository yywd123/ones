# igfx-probe GPGPU 测试内核（OpenCL C 源）

这些 `.cl` 是 `tests/igfx_probe/src/igfx_*_kernel.h` 里嵌入的 Gen9/SKL 机器码的
**规范源码**；宿主机用 IGC 2.5.12 离线编译后抽 `.text.<kernel>` 段生成头文件。
所有 12 个内核在当前工具链下重新编译都与头文件数组逐字节一致（sha256 见下）。

## 重新生成/校验

```sh
cd <IGC wrapper dir>
FCL_LIB=libigdfcl.so.2 ./fcl_compile x.cl x.spv          # 默认 -cl-std=CL2.0
IGC_LIB=libigc.so.2 ./igc_compile x.spv x_skl.bin        # 默认 -igc_opts='EnableOCLConv=1'
# 抽 ELF 的 .text.<kernel> 段，对比 tests/igfx_probe/src/igfx_*_kernel.h 数组
```

## 内核清单

| 源文件 | 头文件 | .text 段 | 字节 | sha256（前 12 位） | 用途/要点 |
|---|---|---|---|---|---|
| add1.cl | igfx_add1_kernel.h | .text.add1 | 448 | e2a1b1da1f93 | add1 真机首通 kernel（SIMD32） |
| saxpy2.cl | igfx_saxpy2_kernel.h | .text.saxpy2 | 448 | 6a52d93bda51 | saxpy v1 baseline（1 float/thread） |
| saxpy2_v4.cl | igfx_saxpy2_v4_kernel.h | .text.saxpy2_v4 | 512 | 369f714a1700 | saxpy float4（4 float/thread） |
| saxpy2_v4x8.cl | igfx_saxpy2_v4x8_kernel.h | .text.saxpy2_v4x8 | 3072 | dbc7bba6de88 | saxpy 32 float/thread（非合并反例） |
| saxpy2_gs8.cl | igfx_saxpy2_gs8_kernel.h | .text.saxpy2_gs8 | 3008 | f0d4077dbda9 | saxpy 512 组最优（k*32 stride） |
| saxpy2_mt.cl | igfx_saxpy2_mt_kernel.h | .text.saxpy2_mt | 576 | 16e5317dbc0d | 256 线程/组（8 硬件线程）saxpy |
| sgemm_naive2.cl | igfx_sgemm_naive2_kernel.h | .text.sgemm_naive2 | 2304 | 8f68ce5f8b95 | SGEMM naive（3 buffer） |
| sgemm_tile4x4.cl | igfx_sgemm_tile4x4_kernel.h | .text.sgemm_tile4x4 | 2560 | d2417e17592b | SGEMM 无 SLM tile（4×4/thread，SIMD32） |
| sgemm_slm.cl | igfx_sgemm_slm_kernel.h | .text.sgemm_slm | 2496 | 59c026c4fab6 | SGEMM SLM 32×32 tile + barrier |
| int8_dot_w.cl | igfx_int8_dot_w_kernel.h | .text.int8_dot_w | 1280 | d4cf58f87bee | int8 dot uint32 逐字节 |
| int8_dot_u4.cl | igfx_int8_dot_u4_kernel.h | .text.int8_dot_u4 | 3200 | b5133b1e8690 | int8 dot 4×uint32 循环（8.26×） |
| slm_test.cl | igfx_slm_test_kernel.h | .text.slm_test | 640 | 1baa8d64d971 | SLM `__local int[256]` + barrier |

要点：除 add1/saxpy2 等基础 kernel 外，需要 32 线程/组的 kernel 都显式写
`__attribute__((intel_reqd_sub_group_size(32)))`（写成 `reqd_sub_group_size` 无效）；
需要 8 个硬件线程的 kernel 用 `__attribute__((reqd_work_group_size(256,1,1)))`，
并用 `get_group_id(0)*local_size + get_local_id(0)` 避免 IGC 往 payload 塞 enqueued_local_size。
int8 内核用 `uint*` 读避免 `char*` 生成 stateless 指针；`#pragma unroll 1` 压住常量循环的 17KB
代码膨胀。4×4/thread 的 64×64 SLM tile 因 `private_size: 2048` spill 未通过真机，暂未收入。
