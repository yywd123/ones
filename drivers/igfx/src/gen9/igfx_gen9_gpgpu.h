#pragma once

#include <stdint.h>

#include "igfx_gen9_display.h"
#include "igfx_gen9_gtt.h"

/* 池内布局（offset 相对 pool.gpa；所有 SBA base 都设成 pool.gpa，所以这些
 * offset 同时就是各 offset 字段的值）。池一页 = 4KB。 */
#define IGFX_GEN9_GPGPU_RSS_A 0x80u
#define IGFX_GEN9_GPGPU_RSS_B 0xC0u
#define IGFX_GEN9_GPGPU_RSS_C 0x140u
#define IGFX_GEN9_GPGPU_BT 0x100u
#define IGFX_GEN9_GPGPU_PAYLOAD 0x200u
#define IGFX_GEN9_GPGPU_PAYLOAD_MT 0x500000u
#define IGFX_GEN9_GPGPU_SCRATCH 0x600000u /* 2MB free tail：register spill scratch */ /* 256 线程组 payload 1600B，避开 2MB bench buffer */
#define IGFX_GEN9_GPGPU_DONE 0x300u
#define IGFX_GEN9_GPGPU_DONE_VALUE 0xC0FFEE01u
#define IGFX_GEN9_GPGPU_IDD 0x400u
#define IGFX_GEN9_GPGPU_RING 0x2000u
#define IGFX_GEN9_GPGPU_RING_BYTES 0x1000u
#define IGFX_GEN9_GPGPU_KERNEL 0x10000u
#define IGFX_GEN9_GPGPU_BUF_A 0x20000u
#define IGFX_GEN9_GPGPU_BUF_B 0x20100u
#define IGFX_GEN9_GPGPU_POOL_BYTES 0x800000u /* 8 MiB：bench buffer 需要连续页 */
#define IGFX_GEN9_GPGPU_POOL_PAGES (IGFX_GEN9_GPGPU_POOL_BYTES >> 12)
#define IGFX_GEN9_GPGPU_BUF_COUNT 64u
#define IGFX_GEN9_GPGPU_BUF_BYTES (IGFX_GEN9_GPGPU_BUF_COUNT * 4u)

/* saxpy bench：A/B 各 512K float = 2MB（R32_UINT buffer surface 长度上限）。 */
#define IGFX_GEN9_GPGPU_BENCH_A 0x40000u
#define IGFX_GEN9_GPGPU_BENCH_B 0x240000u
#define IGFX_GEN9_GPGPU_BENCH_ELEMS 524288u
#define IGFX_GEN9_GPGPU_BENCH_BYTES (IGFX_GEN9_GPGPU_BENCH_ELEMS * 4u)

/* SGEMM 256x256：A/B/C 各 256KB（每个 buffer < 2MB surface 上限）。 */
#define IGFX_GEN9_GPGPU_SGEMM_N 256u
#define IGFX_GEN9_GPGPU_SGEMM_BYTES (IGFX_GEN9_GPGPU_SGEMM_N * IGFX_GEN9_GPGPU_SGEMM_N * 4u)
#define IGFX_GEN9_GPGPU_SGEMM_A 0x40000u
#define IGFX_GEN9_GPGPU_SGEMM_B 0x140000u
#define IGFX_GEN9_GPGPU_SGEMM_C 0x240000u

/* int8 dot：4096 行 × 256 字节/行（A/B 各 1MB，C 4096×int32）。 */
#define IGFX_GEN9_GPGPU_I8_N 4096u
#define IGFX_GEN9_GPGPU_I8_K 256u
#define IGFX_GEN9_GPGPU_I8_GROUPS (IGFX_GEN9_GPGPU_I8_N / 32u)
#define IGFX_GEN9_GPGPU_I8_BYTES (IGFX_GEN9_GPGPU_I8_N * IGFX_GEN9_GPGPU_I8_K)
#define IGFX_GEN9_GPGPU_I8_A 0x40000u
#define IGFX_GEN9_GPGPU_I8_B 0x140000u
#define IGFX_GEN9_GPGPU_I8_C 0x240000u

typedef struct igfx_gen9_gpgpu_result {
    uint32_t pool_first_page;
    uint32_t pool_pages;
    uint32_t ring_phys;
    int pool_error;
    int open_error;
    uint32_t fw_gt_ack;
    uint32_t fw_render_ack;
    uint32_t rb_ctl;
    uint32_t rb_start;
    uint32_t rb_tail;
    uint32_t rb_head;
    uint32_t saved_ctl;
    uint32_t saved_start;
    uint32_t saved_tail;
    uint32_t saved_head;
    int pre_submit;
    uint32_t pre_head;
    uint32_t pre_polls;
    uint32_t pre_marker;
    uint32_t pre_m2;
    int scratch_submit;
    uint32_t scratch_head;
    uint32_t scratch_val;
    int eot_submit;
    uint32_t eot_head;
    uint32_t eot_polls;
    uint32_t eot_marker;
    int eot_variant;
    int recover_ret;
    uint32_t var_tried;
    int var_submit[9];
    uint32_t var_head[9];
    uint32_t var_marker[9];
    uint32_t var_polls;
    uint32_t stage1_head;
    int stage1_submit;
    uint32_t stage1_polls;
    uint32_t stage1_marker;
    uint32_t s1_excc;
    uint32_t s1_ipeir;
    uint32_t s1_ipehr;
    uint32_t s1_instps;
    uint32_t s1_acthd;
    uint32_t s1_dmafadd;
    uint32_t s1_mode;
    uint32_t s1_eir;
    uint32_t s1_esr;
    uint32_t s1_emr;
    uint32_t s1_instdone;
    uint32_t s1_bbstate;
    uint32_t s1_thr;
    uint32_t s1_thr_udw;
    uint32_t s1_fefsm2;
    uint32_t stage1_bad;
    uint32_t stage1_touched;
    int abs_submit;
    uint32_t abs_head;
    uint32_t abs_polls;
    uint32_t abs_marker;
    uint32_t abs_bad;
    int ksp_abs_used;
    uint32_t stage2_head;
    int stage2_submit;
    uint32_t stage2_polls;
    uint32_t stage2_marker;
    uint32_t end_excc;
    uint32_t end_ipeir;
    uint32_t end_ipehr;
    uint32_t end_instps;
    uint32_t end_acthd;
    uint32_t end_dmafadd;
    uint32_t end_mode;
    uint32_t end_eir;
    uint32_t end_esr;
    uint32_t end_emr;
    uint32_t end_instdone;
    uint32_t end_bbstate;
    int bad_submit;
    uint32_t bad_head;
    uint32_t bad_excc;
    uint32_t bad_eir;
    uint32_t bad_esr;
    uint32_t bad_mode;
    uint32_t stage2_bad;
    uint32_t first_bad_index;
    uint32_t first_bad_got;
    uint32_t first_bad_want;
} igfx_gen9_gpgpu_result_t;

typedef struct igfx_gen9_gpgpu_bench {
    int pool_error;
    uint32_t pool_first_page;
    uint32_t pool_pages;
    int open_error;
    int submit;
    uint32_t polls;
    uint32_t marker;
    uint32_t groups;
    uint32_t count;
    uint32_t floats_per_thread;
    uint32_t l3cntl;
    uint64_t tsc_cycles;
    uint64_t tsc_best;
    uint64_t tsc_rep[3];
    uint32_t bad;
    uint32_t first_bad_index;
    uint32_t first_bad_got;
    uint32_t first_bad_want;
} igfx_gen9_gpgpu_bench_t;

/* 把 RSS/binding table/payload/IDD/kernel 写进池（不动 a/b 数据）。 */
int igfx_gen9_gpgpu_prepare_memory(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool, const uint8_t *kernel,
        uint32_t kernel_bytes);
/* 组装一条最小 dispatch 流（64 dword），返回 dword 数，0 表示失败。 */
uint32_t igfx_gen9_gpgpu_build_packets(const igfx_gen9_gtt_pool_t *pool,
        uint32_t group_count_x, uint32_t *cmd, uint32_t capacity_dwords);
/* 选池 → 摆状态 → RCS 提交（1 组、4 组各一次）→ BAR2 读回校验。 */
int igfx_gen9_gpgpu_run(igfx_gen9_display_t *display, const uint8_t *kernel,
        uint32_t kernel_bytes, igfx_gen9_gpgpu_result_t *out);
/* 大批量 saxpy2（y=2*x+y）单次 dispatch + TSC 计时 + 逐元素校验。 */
int igfx_gen9_gpgpu_run_saxpy(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t count,
        uint32_t floats_per_thread, igfx_gen9_gpgpu_bench_t *out);
/* 256 线程组（8 个 SIMD32 硬件线程）saxpy2 float4。 */
int igfx_gen9_gpgpu_run_saxpy_mt(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t count,
        uint32_t local_size, igfx_gen9_gpgpu_bench_t *out);
/* SLM + barrier 真机验证：256 线程/组，1KB local memory，b[i]=a[(i+1)&255]。 */
int igfx_gen9_gpgpu_run_slm_test(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes,
        igfx_gen9_gpgpu_bench_t *out);
/* 256x256 SGEMM（3 buffer，32 线程/组）：groups 由 kernel 的 tile 组织决定。 */
int igfx_gen9_gpgpu_run_sgemm(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out);
/* SGEMM SLM 版：256 线程/组（8 个硬件线程），8448B local memory + barrier。 */
int igfx_gen9_gpgpu_run_sgemm_slm(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out);
/* int8 行内点积（3 个 buffer，32 线程/组）。 */
int igfx_gen9_gpgpu_run_int8dot(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out);
