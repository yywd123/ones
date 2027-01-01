#include "igfx_gen9_gpgpu.h"

#include <stddef.h>

#include "igfx_gen9_rcs.h"

#define GPGPU_HDR_PIPELINE_SELECT 0x69041312u /* pipeline=GPGPU(2), mask bits=0x13 */
#define GPGPU_HDR_PIPELINE_SELECT_3D 0x69041310u /* pipeline=3D(0), mask bits=0x13 */
#define GPGPU_HDR_MI_LRI 0x11000001u
#define GPGPU_HDR_PIPE_CONTROL 0x7a000004u
#define GPGPU_HDR_SBA 0x61010011u
#define GPGPU_HDR_VFE 0x70000007u
#define GPGPU_HDR_MEDIA_FLUSH 0x70040000u
#define GPGPU_HDR_MIDL 0x70020002u
#define GPGPU_HDR_WALKER 0x7105000du
#define GPGPU_HDR_MI_FLUSH_DW 0x13040003u

#define GPGPU_LRI_REG 0x7034u
#define GPGPU_LRI_VALUE 0x60000000u
#define GPGPU_PIPE_CONTROL_INVAL_FLAGS 0x00140cbcu /* TLB+IC+Tex+VF+DC+Const+State inval + CS stall + flush */
#define GPGPU_PIPE_CONTROL_FLUSH_FLAGS 0x00001021u /* RT+Depth cache flush + DC flush */
#define GPGPU_PIPE_CONTROL_WRITE_FLAGS 0x01104080u /* QW write + CS stall + GGTT + flush enable */
#define GPGPU_PIPE_CONTROL_PIPE_INVAL 0x00000c0cu /* Tex+Const+State+IC invalidate */
#define GPGPU_PIPE_CONTROL_FLUSH_STALL 0x00101021u /* RT+Depth+DC flush + CS stall */
#define GPGPU_PIPE_CONTROL_CS_STALL 0x00100000u
#define GPGPU_VFE_THREADS 32u
#define GPGPU_VFE_MAX_THREADS 167u /* SKL GT2: 56 threads/subslice x 3 - 1 */
#define GPGPU_VFE_URB_ENTRIES 2u
#define GPGPU_VFE_URB_ALLOC 2u
#define GPGPU_VFE_CURBE_ALLOC 8u /* ALIGN(per_thread 6 + cross 2, 2) */
#define GPGPU_PER_THREAD_REGS 6u /* local_id x/y/z: SIMD32 each 2 GRF */
#define GPGPU_INDIRECT_DATA_BYTES 256u /* cross 64B + per-thread 192B */
#define GPGPU_MOCS 4u /* SKL MOCS 表项：LLC/eLLC, WB */
#define GPGPU_HDR_3DSTATE_CC_PTRS 0x780e0000u
#define GPGPU_SIMD_SIZE 2u /* SIMD32（IGC 内核 simd_size=32；0=8,1=16,2=32） */

/* RENDER_SURFACE_STATE（gen90）buffer 分支：Surface Type=4 SURFTYPE_BUFFER，
 * Surface Format=R32_UINT 0xD7（IGC cmd_shared_enum_g8.h:194，Gen8/9 同表）。 */
#define GPGPU_RSS_SURFTYPE_BUFFER 0x80000000u
#define GPGPU_RSS_FORMAT_R32_UINT 0xD7u

static volatile uint8_t *pool_at(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool, uint32_t offset)
{
    return display->fb.base + pool->gpa + offset;
}

static void wr32(volatile uint8_t *base, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
}

static uint32_t rd32(volatile uint8_t *base, uint32_t offset)
{
    return *(volatile uint32_t *)(base + offset);
}

static void zero32(volatile uint8_t *base, uint32_t offset, uint32_t dwords)
{
    for (uint32_t i = 0; i < dwords; i++)
        wr32(base, offset + i * 4u, 0u);
}

static void write_rss(volatile uint8_t *pool, uint32_t offset,
        uint32_t buffer_gpa, uint32_t length)
{
    zero32(pool, offset, 16u);
    uint32_t len_minus_1 = length - 1u;
    /* 偏移/字段对照 Mesa isl_genX(buffer_fill_state_s)：
     * align 4/4，Width=(n-1)&0x7f，Height=(n-1)>>7，Pitch=stride_B-1=3，
     * ShaderChannelSelect=identity(4,5,6,7)，TickMode=LINEAR。 */
    wr32(pool, offset + 0u, GPGPU_RSS_SURFTYPE_BUFFER
        | (GPGPU_RSS_FORMAT_R32_UINT << 18)
        | (1u << 14) | (1u << 16));
    wr32(pool, offset + 4u, GPGPU_MOCS << 24);
    wr32(pool, offset + 8u, (len_minus_1 & 0x7fu)
        | (((len_minus_1 >> 7) & 0x3fffu) << 16));
    wr32(pool, offset + 12u, 3u);
    wr32(pool, offset + 28u, (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16));
    wr32(pool, offset + 32u, buffer_gpa);
    wr32(pool, offset + 36u, 0u);
}

static uint32_t slm_size_code(uint32_t bytes)
{
    if (bytes == 0u)
        return 0u;
    uint32_t pow2 = 1024u;
    while (pow2 < bytes && pow2 < 65536u)
        pow2 <<= 1;
    uint32_t e = 0u;
    while ((1u << e) < pow2)
        e++;
    return e - 9u;
}

static int prepare_layout_n(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool, const uint8_t *kernel,
        uint32_t kernel_bytes, const uint32_t *buf_off, uint32_t nbuf,
        uint32_t buf_bytes, uint32_t local_size, uint32_t payload_off,
        uint32_t slm_bytes, int barrier)
{
    if (!display || !pool || !kernel || kernel_bytes == 0u
            || kernel_bytes > IGFX_GEN9_GPGPU_BUF_A - IGFX_GEN9_GPGPU_KERNEL)
        return -1;
    if (nbuf < 2u || nbuf > 3u || buf_bytes == 0u || buf_bytes > 0x200000u)
        return -3;
    if (local_size == 0u || (local_size & 31u) != 0u || local_size > 5120u)
        return -3;
    uint32_t hw_threads = local_size >> 5;
    if (hw_threads == 0u || hw_threads > 167u || (payload_off & 63u) != 0u)
        return -3;
    uint32_t payload_bytes = (64u + GPGPU_PER_THREAD_REGS * 32u * hw_threads + 63u) & ~63u;
    if (payload_off > IGFX_GEN9_GPGPU_POOL_BYTES
            || payload_bytes > IGFX_GEN9_GPGPU_POOL_BYTES - payload_off)
        return -3;
    for (uint32_t i = 0u; i < nbuf; i++) {
        if (buf_off[i] > IGFX_GEN9_GPGPU_POOL_BYTES
                || buf_bytes > IGFX_GEN9_GPGPU_POOL_BYTES - buf_off[i])
            return -3;
    }
    if (pool->count < IGFX_GEN9_GPGPU_POOL_PAGES
            || pool->gpa + IGFX_GEN9_GPGPU_POOL_BYTES > display->fb.length)
        return -2;

    static const uint32_t rss_off[3] = {
        IGFX_GEN9_GPGPU_RSS_A, IGFX_GEN9_GPGPU_RSS_B, IGFX_GEN9_GPGPU_RSS_C
    };
    volatile uint8_t *mem = pool_at(display, pool, 0u);
    uint32_t gpa[3] = { 0u, 0u, 0u };
    for (uint32_t i = 0u; i < nbuf; i++) {
        gpa[i] = (uint32_t)(pool->gpa + buf_off[i]);
        write_rss(mem, rss_off[i], gpa[i], buf_bytes);
    }

    zero32(mem, IGFX_GEN9_GPGPU_BT, 4u);
    for (uint32_t i = 0u; i < nbuf; i++)
        wr32(mem, IGFX_GEN9_GPGPU_BT + i * 4u, rss_off[i]);

    /* group payload（跨线程 64B + per-thread local_id 192B）：
     * global_id_offset@0, local_size@12, buffer_address arg0..@32,40,48,
     * 2-arg 内核的 enqueued_local_size@48；3-arg 内核没有该字段。 */
    zero32(mem, payload_off, payload_bytes / 4u);
    wr32(mem, payload_off + 12u, local_size);
    wr32(mem, payload_off + 16u, 1u);
    wr32(mem, payload_off + 20u, 1u);
    for (uint32_t i = 0u; i < nbuf; i++) {
        wr32(mem, payload_off + 32u + i * 8u, gpa[i]);
        wr32(mem, payload_off + 36u + i * 8u, 0u);
    }
    if (nbuf == 2u) {
        wr32(mem, payload_off + 48u, local_size);
        wr32(mem, payload_off + 52u, 1u);
        wr32(mem, payload_off + 56u, 1u);
    }
    /* SKL Indirect Payload：跨线程参数(2 GRF)后跟每个硬件线程的 per-thread
     * local_id 块(6 GRF)。SIMD32 布局：x=GRF0(lane0..15)+GRF1(lane16..31)，
     * y/z 同理；硬件线程 t 的 local_id = t*32+lane。 */
    for (uint32_t t = 0u; t < hw_threads; t++) {
        uint32_t base = payload_off + 64u + t * GPGPU_PER_THREAD_REGS * 32u;
        for (uint32_t lane = 0u; lane < 32u; lane++) {
            uint32_t v = t * 32u + lane;
            uint32_t half = lane >> 4;
            uint32_t idx = lane & 15u;
            uint32_t a = base + half * 32u + (idx >> 1) * 4u;
            uint32_t cur = rd32(mem, a);
            wr32(mem, a, (idx & 1u) ? (cur | (v << 16))
                                    : ((cur & 0xffff0000u) | v));
        }
    }

    /* IDD（32B）：KSP=池内偏移（相对 Instruction Base），Denorm=SetByKernel，
     * BT ptr=0x100/count=nbuf，ConstantURBEntryReadLength=6（local_id 6 GRF），
     * threads=ceil(32/32)=1，Cross-Thread Constant Read Length=64B>>5=2。 */
    zero32(mem, IGFX_GEN9_GPGPU_IDD, 8u);
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 0u, IGFX_GEN9_GPGPU_KERNEL);
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 8u, 0x00080000u);
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 16u, 0x00000100u | nbuf);
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 20u, GPGPU_PER_THREAD_REGS << 16);
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 24u, hw_threads
        | (slm_size_code(slm_bytes) << 16) | (barrier ? (1u << 21) : 0u));
    wr32(mem, IGFX_GEN9_GPGPU_IDD + 28u, 2u);

    volatile uint8_t *dst = mem + IGFX_GEN9_GPGPU_KERNEL;
    for (uint32_t i = 0; i < kernel_bytes; i++)
        dst[i] = kernel[i];
    return 0;
}

int igfx_gen9_gpgpu_prepare_memory(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool, const uint8_t *kernel,
        uint32_t kernel_bytes)
{
    uint32_t offs[2] = { IGFX_GEN9_GPGPU_BUF_A, IGFX_GEN9_GPGPU_BUF_B };
    return prepare_layout_n(display, pool, kernel, kernel_bytes, offs, 2u,
        IGFX_GEN9_GPGPU_BUF_BYTES, 32u, IGFX_GEN9_GPGPU_PAYLOAD, 0u, 0);
}

static uint32_t build_packets_cfg(const igfx_gen9_gtt_pool_t *pool,
        uint32_t group_count_x, uint32_t hw_threads, uint32_t indirect_bytes,
        uint32_t payload_off, uint32_t curbe_alloc, uint32_t l3cntl_write,
        uint32_t *cmd, uint32_t capacity_dwords)
{
    if (!pool || !cmd || group_count_x == 0u || capacity_dwords < 128u)
        return 0u;
    uint32_t base = (uint32_t)pool->gpa;
    uint32_t n = 0u;

    cmd[n++] = GPGPU_HDR_PIPELINE_SELECT_3D;
    cmd[n++] = 0u; /* MI_NOOP：MI_LRI 前必须有 NOOP（否则 hw 可能忽略装载） */
    /* 不写 GEN8_L3CNTLREG(0x7034)：0x60000000 会让 GPGPU_WALKER 派发后永不退休，
     * 保持固件值即可；这里保留 3 个 NOOP 占位以稳定流长度。 */
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u; /* MI_NOOP */
    if (l3cntl_write != 0u) {
        cmd[n++] = GPGPU_HDR_MI_LRI;
        cmd[n++] = 0x7034u; /* L3CNTLREG：保留默认字段，只按需开 SLM */
        cmd[n++] = l3cntl_write;
    }
    cmd[n++] = GPGPU_HDR_MI_LRI;
    cmd[n++] = 0x2248u; /* GEN9_CTX_PREEMPT_REG */
    cmd[n++] = 0u;

    /* gen9 上 VF cache invalidate 前要先发一条空 PIPE_CONTROL。 */
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;

    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_INVAL_FLAGS;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;

    /* STATE_BASE_ADDRESS 19 dw：所有 base 指向 pool.gpa，所有 offset 字段相对它。 */
    cmd[n++] = GPGPU_HDR_SBA;
    cmd[n++] = (base & 0xfffff000u) | 1u | (GPGPU_MOCS << 4);
    cmd[n++] = 0u;
    cmd[n++] = GPGPU_MOCS << 16; /* Stateless MOCS */
    cmd[n++] = (base & 0xfffff000u) | 1u | (GPGPU_MOCS << 4); /* Surface */
    cmd[n++] = 0u;
    cmd[n++] = (base & 0xfffff000u) | 1u | (GPGPU_MOCS << 4); /* Dynamic */
    cmd[n++] = 0u;
    cmd[n++] = (base & 0xfffff000u) | 1u | (GPGPU_MOCS << 4); /* Indirect Object */
    cmd[n++] = 0u;
    cmd[n++] = (base & 0xfffff000u) | 1u | (GPGPU_MOCS << 4); /* Instruction */
    cmd[n++] = 0u;
    cmd[n++] = 0xfffff001u; /* General size */
    cmd[n++] = 0xfffff001u; /* Dynamic size */
    cmd[n++] = 0xfffff001u; /* Indirect size */
    cmd[n++] = 0xfffff001u; /* Instruction size */
    cmd[n++] = 1u | (GPGPU_MOCS << 4); /* Bindless base lo (0) + modify */
    cmd[n++] = 0u; /* Bindless base hi */
    cmd[n++] = 0u; /* Bindless size */

    /* 切到 GPGPU：文档要求先 stalling flush，再 invalidate 只读缓存。 */
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_FLUSH_STALL;
    cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u;
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_PIPE_INVAL;
    cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u;
    /* GPGPU 前清 COLOR_CALC_STATE Valid（Broadwell PRM、Gen9 也建议）。 */
    cmd[n++] = GPGPU_HDR_3DSTATE_CC_PTRS;
    cmd[n++] = 0u;
    cmd[n++] = GPGPU_HDR_PIPELINE_SELECT;

    /* MEDIA_VFE_STATE 前需要 stalling PIPE_CONTROL。 */
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_CS_STALL;
    cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u;

    /* MEDIA_VFE_STATE 9 dw：MaxThreads=167，URB entries=2，URB alloc=2，
     * CURBE alloc=2，Reset Gateway Timer=1（位在 dword3 bit7）。 */
    cmd[n++] = GPGPU_HDR_VFE;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = (GPGPU_VFE_MAX_THREADS << 16) | (GPGPU_VFE_URB_ENTRIES << 8)
        | (1u << 7);
    cmd[n++] = 0u;
    cmd[n++] = (GPGPU_VFE_URB_ALLOC << 16) | curbe_alloc;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;

    /* MEDIA_INTERFACE_DESCRIPTOR_LOAD：DW1 保留 0，DW2=32*N，DW3=IDD 字节偏移。 */
    cmd[n++] = GPGPU_HDR_MIDL;
    cmd[n++] = 0u;
    cmd[n++] = 32u;
    cmd[n++] = IGFX_GEN9_GPGPU_IDD;

    /* GPGPU_WALKER 15 dw（gen80 字段名）；当前已选 GPGPU pipeline。 */
    cmd[n++] = GPGPU_HDR_WALKER;
    cmd[n++] = 0u; /* Interface Descriptor Offset */
    cmd[n++] = indirect_bytes; /* Indirect Data Length */
    cmd[n++] = payload_off; /* Indirect Data Start Address */
    cmd[n++] = (GPGPU_SIMD_SIZE << 30) | (hw_threads - 1u); /* SIMD32 + Width Counter Max */
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = group_count_x; /* Thread Group ID X Dimension */
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 1u; /* Y Dimension */
    cmd[n++] = 0u;
    cmd[n++] = 1u; /* Z Dimension */
    cmd[n++] = 0xffffffffu; /* Right Execution Mask: SIMD32 满 32 lane */
    cmd[n++] = 0xffffffffu; /* Bottom Execution Mask */

    cmd[n++] = GPGPU_HDR_MEDIA_FLUSH;
    cmd[n++] = 0u;

    /* 收尾：先 flush 缓存，再单独一条 PIPE_CONTROL 写完成标记（flush+write+CS stall 合一条会踩 KBL 坑）。 */
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_FLUSH_STALL; /* flush 必须带 CS stall，等 walker 退完再冲 */
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;

    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_WRITE_FLAGS;
    cmd[n++] = (base + IGFX_GEN9_GPGPU_DONE) & ~7u;
    cmd[n++] = 0u;
    cmd[n++] = IGFX_GEN9_GPGPU_DONE_VALUE;
    cmd[n++] = 0u;

    /* 切回 3D：同样先 flush+stall、再 invalidate；gen9 回 3D 后按 WA 重发哑 VFE。 */
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_FLUSH_STALL;
    cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u;
    cmd[n++] = GPGPU_HDR_PIPE_CONTROL;
    cmd[n++] = GPGPU_PIPE_CONTROL_PIPE_INVAL;
    cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u; cmd[n++] = 0u;
    cmd[n++] = GPGPU_HDR_PIPELINE_SELECT_3D;
    cmd[n++] = GPGPU_HDR_VFE;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = (GPGPU_VFE_MAX_THREADS << 16) | (GPGPU_VFE_URB_ENTRIES << 8);
    cmd[n++] = 0u;
    cmd[n++] = (GPGPU_VFE_URB_ALLOC << 16);
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;

    cmd[n++] = GPGPU_HDR_MI_FLUSH_DW;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    cmd[n++] = 0u;
    if ((n & 1u) != 0u)
        cmd[n++] = 0u; /* 补齐到偶数 dword */
    return n;
}

uint32_t igfx_gen9_gpgpu_build_packets(const igfx_gen9_gtt_pool_t *pool,
        uint32_t group_count_x, uint32_t *cmd, uint32_t capacity_dwords)
{
    return build_packets_cfg(pool, group_count_x, 1u,
        GPGPU_INDIRECT_DATA_BYTES, IGFX_GEN9_GPGPU_PAYLOAD,
        GPGPU_VFE_CURBE_ALLOC, 0u, cmd, capacity_dwords);
}

static void fill_buffers(volatile uint8_t *mem, uint32_t sentinel)
{
    for (uint32_t i = 0; i < IGFX_GEN9_GPGPU_BUF_COUNT; i++) {
        wr32(mem, IGFX_GEN9_GPGPU_BUF_A + i * 4u, i);
        wr32(mem, IGFX_GEN9_GPGPU_BUF_B + i * 4u, sentinel);
    }
}

static void check_range(volatile uint8_t *mem, uint32_t first, uint32_t last,
        igfx_gen9_gpgpu_result_t *res, uint32_t *bad, uint32_t *first_bad)
{
    for (uint32_t i = first; i < last; i++) {
        uint32_t want = i + 1u;
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_BUF_B + i * 4u);
        if (got != want) {
            (*bad)++;
            if (*first_bad == UINT32_MAX) {
                *first_bad = i;
                res->first_bad_index = i;
                res->first_bad_got = got;
                res->first_bad_want = want;
            }
        }
    }
}

static uint32_t wait_done(volatile uint8_t *mem, uint32_t limit)
{
    for (uint32_t i = 0; i < limit; i++) {
        if (rd32(mem, IGFX_GEN9_GPGPU_DONE) == IGFX_GEN9_GPGPU_DONE_VALUE)
            return i + 1u;
    }
    return 0u;
}


static inline uint64_t bench_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static const uint32_t saxpy_x_bits[64] = {
    0x00000000u, 0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u, 0x40a00000u, 0x40c00000u, 0x40e00000u,
    0x41000000u, 0x41100000u, 0x41200000u, 0x41300000u, 0x41400000u, 0x41500000u, 0x41600000u, 0x41700000u,
    0x41800000u, 0x41880000u, 0x41900000u, 0x41980000u, 0x41a00000u, 0x41a80000u, 0x41b00000u, 0x41b80000u,
    0x41c00000u, 0x41c80000u, 0x41d00000u, 0x41d80000u, 0x41e00000u, 0x41e80000u, 0x41f00000u, 0x41f80000u,
    0x42000000u, 0x42040000u, 0x42080000u, 0x420c0000u, 0x42100000u, 0x42140000u, 0x42180000u, 0x421c0000u,
    0x42200000u, 0x42240000u, 0x42280000u, 0x422c0000u, 0x42300000u, 0x42340000u, 0x42380000u, 0x423c0000u,
    0x42400000u, 0x42440000u, 0x42480000u, 0x424c0000u, 0x42500000u, 0x42540000u, 0x42580000u, 0x425c0000u,
    0x42600000u, 0x42640000u, 0x42680000u, 0x426c0000u, 0x42700000u, 0x42740000u, 0x42780000u, 0x427c0000u,
};

static const uint32_t saxpy_exp_bits[64] = {
    0x3f800000u, 0x40400000u, 0x40a00000u, 0x40e00000u, 0x41100000u, 0x41300000u, 0x41500000u, 0x41700000u,
    0x41880000u, 0x41980000u, 0x41a80000u, 0x41b80000u, 0x41c80000u, 0x41d80000u, 0x41e80000u, 0x41f80000u,
    0x42040000u, 0x420c0000u, 0x42140000u, 0x421c0000u, 0x42240000u, 0x422c0000u, 0x42340000u, 0x423c0000u,
    0x42440000u, 0x424c0000u, 0x42540000u, 0x425c0000u, 0x42640000u, 0x426c0000u, 0x42740000u, 0x427c0000u,
    0x42820000u, 0x42860000u, 0x428a0000u, 0x428e0000u, 0x42920000u, 0x42960000u, 0x429a0000u, 0x429e0000u,
    0x42a20000u, 0x42a60000u, 0x42aa0000u, 0x42ae0000u, 0x42b20000u, 0x42b60000u, 0x42ba0000u, 0x42be0000u,
    0x42c20000u, 0x42c60000u, 0x42ca0000u, 0x42ce0000u, 0x42d20000u, 0x42d60000u, 0x42da0000u, 0x42de0000u,
    0x42e20000u, 0x42e60000u, 0x42ea0000u, 0x42ee0000u, 0x42f20000u, 0x42f60000u, 0x42fa0000u, 0x42fe0000u,
};

int igfx_gen9_gpgpu_run_saxpy(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t count,
        uint32_t floats_per_thread, igfx_gen9_gpgpu_bench_t *out)
{
    if (!display || !kernel || !out || count == 0u
            || count > IGFX_GEN9_GPGPU_BENCH_ELEMS
            || floats_per_thread == 0u
            || (count % (floats_per_thread * 32u)) != 0u)
        return -1;
    igfx_gen9_gpgpu_bench_t res = { 0 };
    res.first_bad_index = UINT32_MAX;
    res.count = count;
    res.floats_per_thread = floats_per_thread;
    res.groups = count / (floats_per_thread * 32u);
    uint32_t buf_bytes = count * 4u;

    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -2;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    uint32_t offs[2] = { IGFX_GEN9_GPGPU_BENCH_A, IGFX_GEN9_GPGPU_BENCH_B };
    ret = prepare_layout_n(display, &pool, kernel, kernel_bytes, offs, 2u,
        buf_bytes, 32u, IGFX_GEN9_GPGPU_PAYLOAD, 0u, 0);
    if (ret != 0) {
        *out = res;
        return -3;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);

    igfx_gen9_rcs_t rcs;
    ret = igfx_gen9_rcs_open(&rcs, display,
        pool.gpa + IGFX_GEN9_GPGPU_RING,
        pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
        IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = ret;
    if (ret != 0) {
        *out = res;
        return -4;
    }
    uint32_t cmd[160];
    uint32_t dwords = igfx_gen9_gpgpu_build_packets(&pool, res.groups,
        cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }
    res.tsc_best = UINT64_MAX;
    for (uint32_t rep = 0u; rep < 3u; rep++) {
        for (uint32_t i = 0; i < count; i++) {
            wr32(mem, IGFX_GEN9_GPGPU_BENCH_A + i * 4u,
                saxpy_x_bits[i & 63u]);
            wr32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u, 0x3f800000u);
        }
        wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
        __asm__ volatile("sfence" ::: "memory");
        uint64_t t0 = bench_rdtsc();
        int sub = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 1000000u);
        uint32_t polls = wait_done(mem, 1000000u);
        uint64_t t1 = bench_rdtsc();
        if (sub != 0)
            res.submit = sub;
        res.polls = polls;
        res.marker = polls != 0u ? 1u : 0u;
        res.tsc_rep[rep] = t1 - t0;
        if (res.tsc_rep[rep] < res.tsc_best)
            res.tsc_best = res.tsc_rep[rep];
        if (sub != 0 || polls == 0u)
            break;
    }
    res.tsc_cycles = res.tsc_rep[0];
    uint32_t bad = 0u, first_bad = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u);
        uint32_t want = saxpy_exp_bits[i & 63u];
        if (got != want) {
            bad++;
            if (first_bad == UINT32_MAX) {
                first_bad = i;
                res.first_bad_index = i;
                res.first_bad_got = got;
                res.first_bad_want = want;
            }
        }
    }
    res.bad = bad;
    igfx_gen9_rcs_close(&rcs);
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return res.submit == 0 ? 0 : -6;
}



int igfx_gen9_gpgpu_run_saxpy_mt(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t count,
        uint32_t local_size, igfx_gen9_gpgpu_bench_t *out)
{
    if (!display || !kernel || !out || count == 0u
            || count > IGFX_GEN9_GPGPU_BENCH_ELEMS
            || local_size == 0u || (local_size & 31u) != 0u
            || count % (local_size * 4u) != 0u)
        return -1;
    igfx_gen9_gpgpu_bench_t res = { 0 };
    res.first_bad_index = UINT32_MAX;
    res.count = count;
    res.floats_per_thread = 4u;
    res.groups = count / (local_size * 4u);
    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -2;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    uint32_t offs[2] = { IGFX_GEN9_GPGPU_BENCH_A, IGFX_GEN9_GPGPU_BENCH_B };
    ret = prepare_layout_n(display, &pool, kernel, kernel_bytes, offs, 2u,
        count * 4u, local_size, IGFX_GEN9_GPGPU_PAYLOAD_MT, 0u, 0);
    if (ret != 0) {
        *out = res;
        return -3;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);
    igfx_gen9_rcs_t rcs;
    ret = igfx_gen9_rcs_open(&rcs, display,
        pool.gpa + IGFX_GEN9_GPGPU_RING,
        pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
        IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = ret;
    if (ret != 0) {
        *out = res;
        return -4;
    }
    uint32_t hw_threads = local_size >> 5;
    uint32_t indirect_bytes = 64u + GPGPU_PER_THREAD_REGS * 32u * hw_threads;
    uint32_t curbe_alloc = (GPGPU_PER_THREAD_REGS * hw_threads + 2u);
    if ((curbe_alloc & 1u) != 0u)
        curbe_alloc++;
    uint32_t cmd[160];
    uint32_t dwords = build_packets_cfg(&pool, res.groups, hw_threads,
        indirect_bytes, IGFX_GEN9_GPGPU_PAYLOAD_MT, curbe_alloc, 0u,
        cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }
    res.tsc_best = UINT64_MAX;
    for (uint32_t rep = 0u; rep < 3u; rep++) {
        for (uint32_t i = 0; i < count; i++) {
            wr32(mem, IGFX_GEN9_GPGPU_BENCH_A + i * 4u,
                saxpy_x_bits[i & 63u]);
            wr32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u, 0x3f800000u);
        }
        wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
        __asm__ volatile("sfence" ::: "memory");
        uint64_t t0 = bench_rdtsc();
        int sub = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 1000000u);
        uint32_t polls = wait_done(mem, 1000000u);
        uint64_t t1 = bench_rdtsc();
        if (sub != 0)
            res.submit = sub;
        res.polls = polls;
        res.marker = polls != 0u ? 1u : 0u;
        res.tsc_rep[rep] = t1 - t0;
        if (res.tsc_rep[rep] < res.tsc_best)
            res.tsc_best = res.tsc_rep[rep];
        if (sub != 0 || polls == 0u)
            break;
    }
    res.tsc_cycles = res.tsc_rep[0];
    uint32_t bad = 0u, first_bad = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t want = saxpy_exp_bits[i & 63u];
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u);
        if (got != want) {
            bad++;
            if (first_bad == UINT32_MAX) {
                first_bad = i;
                res.first_bad_index = i;
                res.first_bad_got = got;
                res.first_bad_want = want;
            }
        }
    }
    res.bad = bad;
    igfx_gen9_rcs_close(&rcs);
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return res.submit == 0 ? 0 : -6;
}

int igfx_gen9_gpgpu_run_slm_test(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes,
        igfx_gen9_gpgpu_bench_t *out)
{
    if (!display || !kernel || !out)
        return -1;
    igfx_gen9_gpgpu_bench_t res = { 0 };
    res.first_bad_index = UINT32_MAX;
    res.count = 256u;
    res.groups = 1u;
    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -2;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    uint32_t offs[2] = { IGFX_GEN9_GPGPU_BENCH_A, IGFX_GEN9_GPGPU_BENCH_B };
    ret = prepare_layout_n(display, &pool, kernel, kernel_bytes, offs, 2u,
        1024u, 256u, IGFX_GEN9_GPGPU_PAYLOAD_MT, 1024u, 1);
    if (ret != 0) {
        *out = res;
        return -3;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);
    igfx_gen9_rcs_t rcs;
    ret = igfx_gen9_rcs_open(&rcs, display,
        pool.gpa + IGFX_GEN9_GPGPU_RING,
        pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
        IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = ret;
    if (ret != 0) {
        *out = res;
        return -4;
    }
    uint32_t l3 = igfx_mmio_read32(&display->mmio, 0x7034u);
    res.l3cntl = l3;
    uint32_t cmd[160];
    uint32_t dwords = build_packets_cfg(&pool, 1u, 8u, 1600u,
        IGFX_GEN9_GPGPU_PAYLOAD_MT, 50u, l3 | 1u, cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }
    for (uint32_t i = 0; i < 256u; i++) {
        wr32(mem, IGFX_GEN9_GPGPU_BENCH_A + i * 4u, i);
        wr32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u, 0xdeadbeefu);
    }
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");
    uint64_t t0 = bench_rdtsc();
    res.submit = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 1000000u);
    res.polls = wait_done(mem, 1000000u);
    uint64_t t1 = bench_rdtsc();
    res.marker = res.polls != 0u ? 1u : 0u;
    res.tsc_best = t1 - t0;
    res.tsc_rep[0] = res.tsc_best;
    uint32_t bad = 0u;
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t want = (i + 1u) & 255u;
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_BENCH_B + i * 4u);
        if (got != want) {
            bad++;
            if (res.first_bad_index == UINT32_MAX) {
                res.first_bad_index = i;
                res.first_bad_got = got;
                res.first_bad_want = want;
            }
        }
    }
    res.bad = bad;
    igfx_gen9_rcs_close(&rcs);
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return res.submit == 0 ? 0 : -6;
}

static uint32_t small_int_float_bits(uint32_t v)
{
    if (v == 0u)
        return 0u;
    uint32_t e = 31u - (uint32_t)__builtin_clz(v);
    uint32_t mant = (v << (23u - e)) & 0x7fffffu;
    return ((e + 127u) << 23) | mant;
}

static int run_sgemm_cfg(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        uint32_t local_size, uint32_t slm_bytes, int barrier,
        uint32_t payload_off, igfx_gen9_gpgpu_bench_t *out)
{
    if (!display || !kernel || !out || groups == 0u
            || local_size == 0u || (local_size & 31u) != 0u)
        return -1;
    igfx_gen9_gpgpu_bench_t res = { 0 };
    res.first_bad_index = UINT32_MAX;
    res.count = IGFX_GEN9_GPGPU_SGEMM_N * IGFX_GEN9_GPGPU_SGEMM_N;
    res.groups = groups;

    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -2;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    uint32_t offs[3] = { IGFX_GEN9_GPGPU_SGEMM_A, IGFX_GEN9_GPGPU_SGEMM_B,
        IGFX_GEN9_GPGPU_SGEMM_C };
    ret = prepare_layout_n(display, &pool, kernel, kernel_bytes, offs, 3u,
        IGFX_GEN9_GPGPU_SGEMM_BYTES, local_size, payload_off, slm_bytes,
        barrier);
    if (ret != 0) {
        *out = res;
        return -3;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);

    /* 输入是 0..4 / 1..3 的整数 float，K=256 累加 <=3072 精确可表示；
     * 输出按 row%5 / col%3 查表，用 float bits 逐元素比较。 */
    uint32_t exp_bits[5][3];
    for (uint32_t r5 = 0u; r5 < 5u; r5++) {
        for (uint32_t c3 = 0u; c3 < 3u; c3++) {
            uint32_t sum = 0u;
            for (uint32_t k = 0u; k < IGFX_GEN9_GPGPU_SGEMM_N; k++)
                sum += ((r5 + k) % 5u) * (((k + c3) % 3u) + 1u);
            exp_bits[r5][c3] = small_int_float_bits(sum);
        }
    }

    igfx_gen9_rcs_t rcs;
    ret = igfx_gen9_rcs_open(&rcs, display,
        pool.gpa + IGFX_GEN9_GPGPU_RING,
        pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
        IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = ret;
    if (ret != 0) {
        *out = res;
        return -4;
    }
    uint32_t hw_threads = local_size >> 5;
    uint32_t indirect_bytes = 64u + GPGPU_PER_THREAD_REGS * 32u * hw_threads;
    uint32_t curbe_alloc = GPGPU_PER_THREAD_REGS * hw_threads + 2u;
    if ((curbe_alloc & 1u) != 0u)
        curbe_alloc++;
    uint32_t l3 = 0u;
    if (slm_bytes != 0u)
        l3 = igfx_mmio_read32(&display->mmio, 0x7034u) | 1u;
    res.l3cntl = l3;
    uint32_t cmd[160];
    uint32_t dwords = build_packets_cfg(&pool, groups, hw_threads,
        indirect_bytes, payload_off, curbe_alloc, l3, cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }
    res.tsc_best = UINT64_MAX;
    for (uint32_t rep = 0u; rep < 3u; rep++) {
        for (uint32_t i = 0; i < res.count; i++) {
            wr32(mem, IGFX_GEN9_GPGPU_SGEMM_A + i * 4u,
                small_int_float_bits(i % 5u));
            wr32(mem, IGFX_GEN9_GPGPU_SGEMM_B + i * 4u,
                small_int_float_bits((i % 3u) + 1u));
            wr32(mem, IGFX_GEN9_GPGPU_SGEMM_C + i * 4u, 0xdeadbeefu);
        }
        wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
        __asm__ volatile("sfence" ::: "memory");
        uint64_t t0 = bench_rdtsc();
        int sub = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 1000000u);
        uint32_t polls = wait_done(mem, 1000000u);
        uint64_t t1 = bench_rdtsc();
        if (sub != 0)
            res.submit = sub;
        res.polls = polls;
        res.marker = polls != 0u ? 1u : 0u;
        res.tsc_rep[rep] = t1 - t0;
        if (res.tsc_rep[rep] < res.tsc_best)
            res.tsc_best = res.tsc_rep[rep];
        if (sub != 0 || polls == 0u)
            break;
    }
    res.tsc_cycles = res.tsc_rep[0];
    uint32_t bad = 0u;
    for (uint32_t i = 0; i < res.count; i++) {
        uint32_t row = i / IGFX_GEN9_GPGPU_SGEMM_N;
        uint32_t col = i % IGFX_GEN9_GPGPU_SGEMM_N;
        uint32_t want = exp_bits[row % 5u][col % 3u];
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_SGEMM_C + i * 4u);
        if (got != want) {
            bad++;
            if (res.first_bad_index == UINT32_MAX) {
                res.first_bad_index = i;
                res.first_bad_got = got;
                res.first_bad_want = want;
            }
        }
    }
    res.bad = bad;
    igfx_gen9_rcs_close(&rcs);
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return res.submit == 0 ? 0 : -6;
}


int igfx_gen9_gpgpu_run_sgemm(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out)
{
    return run_sgemm_cfg(display, kernel, kernel_bytes, groups, 32u, 0u, 0,
        IGFX_GEN9_GPGPU_PAYLOAD, out);
}

int igfx_gen9_gpgpu_run_sgemm_slm(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out)
{
    return run_sgemm_cfg(display, kernel, kernel_bytes, groups, 256u, 8448u,
        1, IGFX_GEN9_GPGPU_PAYLOAD_MT, out);
}


int igfx_gen9_gpgpu_run_int8dot(igfx_gen9_display_t *display,
        const uint8_t *kernel, uint32_t kernel_bytes, uint32_t groups,
        igfx_gen9_gpgpu_bench_t *out)
{
    if (!display || !kernel || !out || groups == 0u)
        return -1;
    igfx_gen9_gpgpu_bench_t res = { 0 };
    res.first_bad_index = UINT32_MAX;
    res.count = IGFX_GEN9_GPGPU_I8_N;
    res.groups = groups;
    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -2;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    uint32_t offs[3] = { IGFX_GEN9_GPGPU_I8_A, IGFX_GEN9_GPGPU_I8_B,
        IGFX_GEN9_GPGPU_I8_C };
    ret = prepare_layout_n(display, &pool, kernel, kernel_bytes, offs, 3u,
        IGFX_GEN9_GPGPU_I8_BYTES, 32u, IGFX_GEN9_GPGPU_PAYLOAD, 0u, 0);
    if (ret != 0) {
        *out = res;
        return -3;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);
    igfx_gen9_rcs_t rcs;
    ret = igfx_gen9_rcs_open(&rcs, display,
        pool.gpa + IGFX_GEN9_GPGPU_RING,
        pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
        IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = ret;
    if (ret != 0) {
        *out = res;
        return -4;
    }
    uint32_t cmd[160];
    uint32_t dwords = igfx_gen9_gpgpu_build_packets(&pool, groups, cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }
    uint32_t words = IGFX_GEN9_GPGPU_I8_BYTES / 4u;
    res.tsc_best = UINT64_MAX;
    for (uint32_t rep = 0u; rep < 3u; rep++) {
        for (uint32_t w = 0; w < words; w++) {
            uint32_t va = 0u, vb = 0u;
            for (uint32_t b = 0u; b < 4u; b++) {
                uint32_t idx = w * 4u + b;
                uint32_t a = (idx % 7u) - 3u; /* -3..3 */
                uint32_t bb = (idx % 5u) - 2u; /* -2..2 */
                va |= (a & 0xffu) << (b * 8u);
                vb |= (bb & 0xffu) << (b * 8u);
            }
            wr32(mem, IGFX_GEN9_GPGPU_I8_A + w * 4u, va);
            wr32(mem, IGFX_GEN9_GPGPU_I8_B + w * 4u, vb);
        }
        for (uint32_t i = 0; i < IGFX_GEN9_GPGPU_I8_N; i++)
            wr32(mem, IGFX_GEN9_GPGPU_I8_C + i * 4u, 0xdeadbeefu);
        wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
        __asm__ volatile("sfence" ::: "memory");
        uint64_t t0 = bench_rdtsc();
        int sub = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 1000000u);
        uint32_t polls = wait_done(mem, 1000000u);
        uint64_t t1 = bench_rdtsc();
        if (sub != 0)
            res.submit = sub;
        res.polls = polls;
        res.marker = polls != 0u ? 1u : 0u;
        res.tsc_rep[rep] = t1 - t0;
        if (res.tsc_rep[rep] < res.tsc_best)
            res.tsc_best = res.tsc_rep[rep];
        if (sub != 0 || polls == 0u)
            break;
    }
    res.tsc_cycles = res.tsc_rep[0];
    uint32_t bad = 0u;
    for (uint32_t row = 0; row < IGFX_GEN9_GPGPU_I8_N; row++) {
        int32_t want = 0;
        for (uint32_t k = 0; k < IGFX_GEN9_GPGPU_I8_K; k++) {
            uint32_t idx = row * IGFX_GEN9_GPGPU_I8_K + k;
            int32_t a = (int32_t)(idx % 7u) - 3;
            int32_t b = (int32_t)(idx % 5u) - 2;
            want += a * b;
        }
        uint32_t got = rd32(mem, IGFX_GEN9_GPGPU_I8_C + row * 4u);
        if (got != (uint32_t)want) {
            bad++;
            if (res.first_bad_index == UINT32_MAX) {
                res.first_bad_index = row;
                res.first_bad_got = got;
                res.first_bad_want = (uint32_t)want;
            }
        }
    }
    res.bad = bad;
    igfx_gen9_rcs_close(&rcs);
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return res.submit == 0 ? 0 : -6;
}


int igfx_gen9_gpgpu_run(igfx_gen9_display_t *display, const uint8_t *kernel,
        uint32_t kernel_bytes, igfx_gen9_gpgpu_result_t *out)
{
    if (!display || !kernel || !out)
        return -1;
    igfx_gen9_gpgpu_result_t res = { 0 };
    res.first_bad_index = UINT32_MAX;

    igfx_gen9_gtt_pool_t pool;
    int ret = igfx_gen9_gtt_pool_select(display, IGFX_GEN9_GPGPU_POOL_PAGES,
        &pool);
    res.pool_error = ret;
    if (ret != 0) {
        *out = res;
        return -1;
    }
    res.pool_first_page = pool.first_page;
    res.pool_pages = pool.count;
    res.ring_phys = pool.phys[IGFX_GEN9_GPGPU_RING >> 12];

    if (igfx_gen9_gpgpu_prepare_memory(display, &pool, kernel, kernel_bytes)
            != 0) {
        *out = res;
        return -2;
    }
    volatile uint8_t *mem = pool_at(display, &pool, 0u);
    fill_buffers(mem, 0xdeadbeefu);
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");

    igfx_gen9_rcs_t rcs;
    int open_ret = igfx_gen9_rcs_open(&rcs, display,
                pool.gpa + IGFX_GEN9_GPGPU_RING,
                pool.phys[IGFX_GEN9_GPGPU_RING >> 12],
                IGFX_GEN9_GPGPU_RING_BYTES);
    res.open_error = open_ret;
    res.fw_gt_ack = rcs.fw_gt_ack;
    res.fw_render_ack = rcs.fw_render_ack;
    res.rb_ctl = rcs.rb_ctl;
    res.rb_start = rcs.rb_start;
    res.rb_tail = rcs.rb_tail;
    res.rb_head = rcs.rb_head;
    if (open_ret != 0) {
        *out = res;
        return -3;
    }
    res.saved_ctl = rcs.saved_ctl;
    res.saved_start = rcs.saved_start;
    res.saved_tail = rcs.saved_tail;
    res.saved_head = rcs.saved_head;

    /* -1) 验证命令是否真的被执行：MI_LRI 写 GT scratch（0x4f100）再读回。 */
    uint32_t scmd[4] = {
        0u, GPGPU_HDR_MI_LRI, 0x4f100u, 0x5a5a0001u,
    };
    res.scratch_submit = igfx_gen9_rcs_submit(&rcs, scmd, 4u, 500000u);
    res.scratch_head = rcs.last_head;
    res.scratch_val = igfx_mmio_read32(&display->mmio, 0x4f100u);

    /* 0) 只看 PIPE_CONTROL 写完成标记能不能被 CPU 通过 BAR2 看到。
     * 同时写两处：池内 alias 区（0x600300）和 firmware 自己映射的 surface B（surface_b+0x300）。 */
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");
    uint32_t maddr2 = ((uint32_t)display->surface_b
        + IGFX_GEN9_GPGPU_DONE) & ~7u;
    uint32_t mcmd[24] = {
        GPGPU_HDR_PIPELINE_SELECT_3D,
        GPGPU_HDR_PIPE_CONTROL, GPGPU_PIPE_CONTROL_INVAL_FLAGS,
        0u, 0u, 0u, 0u,
        GPGPU_HDR_PIPE_CONTROL, GPGPU_PIPE_CONTROL_WRITE_FLAGS,
        (uint32_t)(pool.gpa + IGFX_GEN9_GPGPU_DONE) & ~7u,
        0u, IGFX_GEN9_GPGPU_DONE_VALUE, 0u,
        GPGPU_HDR_PIPE_CONTROL, GPGPU_PIPE_CONTROL_WRITE_FLAGS,
        maddr2, 0u, 0x1234abcdu, 0u,
        0u,
    };
    res.pre_submit = igfx_gen9_rcs_submit(&rcs, mcmd, 20u, 500000u);
    res.pre_head = rcs.last_head;
    res.pre_polls = wait_done(mem, 200000u);
    res.pre_marker = res.pre_polls != 0u ? 1u : 0u;
    res.pre_m2 = *(volatile uint32_t *)(display->fb.base + maddr2);
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");

    uint32_t cmd[160];
    uint32_t dwords = 0u;

    /* 0.5) EOT-only 空 kernel：验证 walker 派发与完成标记。 */
    static const uint8_t eot_kernel[] = {
        0x01,0x00,0x60,0x00,0x0c,0x02,0x40,0x20,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x00,
        0x06,0x80,0x00,0x00,0x04,0x00,0x00,0x30,0x00,0x10,0x00,0x16,0xc0,0x04,0xc0,0x04,
        0x01,0x4d,0x00,0x20,0x07,0x7f,0x02,0x00,0x31,0x00,0x00,0x07,0x04,0x02,0x00,0x20,
        0xe0,0x0f,0x00,0x06,0x10,0x00,0x00,0x82,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    };
    uint32_t ecmd[160];
    if (igfx_gen9_gpgpu_prepare_memory(display, &pool, eot_kernel,
            (uint32_t)sizeof(eot_kernel)) != 0) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -2;
    }
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");
    uint32_t edwords = igfx_gen9_gpgpu_build_packets(&pool, 1u, ecmd, 160u);
    if (edwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -4;
    }
    res.eot_variant = 5;
    res.var_tried = 1u;
    res.eot_submit = igfx_gen9_rcs_submit(&rcs, ecmd, edwords, 100000u);
    res.eot_head = rcs.last_head;
    res.eot_polls = wait_done(mem, 100000u);
    res.eot_marker = res.eot_polls != 0u ? 1u : 0u;
    if (res.eot_marker == 0u) {
        igfx_gen9_rcs_sample(&rcs);
        res.s1_excc = rcs.dbg_excc;
        res.s1_ipehr = rcs.dbg_ipehr;
        res.s1_acthd = rcs.dbg_acthd;
        res.s1_mode = rcs.dbg_mi_mode;
        res.s1_esr = rcs.dbg_esr;
        res.s1_thr = rcs.dbg_gpgpu_thr;
        res.s1_thr_udw = rcs.dbg_gpgpu_thr_udw;
        res.s1_fefsm2 = rcs.dbg_fe_fsm2;
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return 0;
    }
    /* 还原真正的 kernel 再跑 stage1/2。 */
    if (igfx_gen9_gpgpu_prepare_memory(display, &pool, kernel, kernel_bytes)
            != 0) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -2;
    }
    fill_buffers(mem, 0xdeadbeefu);
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");
    dwords = igfx_gen9_gpgpu_build_packets(&pool, 1u, cmd, 160u);
    if (dwords == 0u) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -4;
    }
    res.stage1_submit = igfx_gen9_rcs_submit(&rcs, cmd, dwords, 500000u);
    res.stage1_head = rcs.last_head;
    res.rb_tail = rcs.rb_tail;
    res.rb_head = rcs.rb_head;
    res.stage1_polls = wait_done(mem, 200000u);
    res.stage1_marker = res.stage1_polls != 0u ? 1u : 0u;
    igfx_gen9_rcs_sample(&rcs);
    res.s1_excc = rcs.dbg_excc;
    res.s1_ipeir = rcs.dbg_ipeir;
    res.s1_ipehr = rcs.dbg_ipehr;
    res.s1_instps = rcs.dbg_instps;
    res.s1_acthd = rcs.dbg_acthd;
    res.s1_dmafadd = rcs.dbg_dmafadd;
    res.s1_mode = rcs.dbg_mi_mode;
    res.s1_eir = rcs.dbg_eir;
    res.s1_esr = rcs.dbg_esr;
    res.s1_emr = rcs.dbg_emr;
    res.s1_instdone = rcs.dbg_instdone;
    res.s1_bbstate = rcs.dbg_bbstate;
    res.s1_thr = rcs.dbg_gpgpu_thr;
    res.s1_thr_udw = rcs.dbg_gpgpu_thr_udw;
    res.s1_fefsm2 = rcs.dbg_fe_fsm2;
    uint32_t bad = 0u, first_bad = UINT32_MAX;
    check_range(mem, 0u, GPGPU_VFE_THREADS, &res, &bad, &first_bad);
    res.stage1_bad = bad;
    for (uint32_t i = GPGPU_VFE_THREADS; i < IGFX_GEN9_GPGPU_BUF_COUNT; i++) {
        if (rd32(mem, IGFX_GEN9_GPGPU_BUF_B + i * 4u) != 0xdeadbeefu)
            res.stage1_touched++;
    }
    if (res.stage1_submit != 0) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -5;
    }

    if (igfx_gen9_gpgpu_prepare_memory(display, &pool, kernel, kernel_bytes)
            != 0) {
        igfx_gen9_rcs_close(&rcs);
        *out = res;
        return -2;
    }
    fill_buffers(mem, 0xdeadbeefu);
    wr32(mem, IGFX_GEN9_GPGPU_DONE, 0u);
    __asm__ volatile("sfence" ::: "memory");
    dwords = igfx_gen9_gpgpu_build_packets(&pool, 2u, cmd, 160u);
    res.stage2_submit = dwords ? igfx_gen9_rcs_submit(&rcs, cmd, dwords,
        500000u) : -1;
    res.stage2_head = rcs.last_head;
    res.stage2_polls = wait_done(mem, 200000u);
    res.stage2_marker = res.stage2_polls != 0u ? 1u : 0u;
    igfx_gen9_rcs_sample(&rcs);
    res.end_excc = rcs.dbg_excc;
    res.end_ipeir = rcs.dbg_ipeir;
    res.end_ipehr = rcs.dbg_ipehr;
    res.end_instps = rcs.dbg_instps;
    res.end_acthd = rcs.dbg_acthd;
    res.end_dmafadd = rcs.dbg_dmafadd;
    res.end_mode = rcs.dbg_mi_mode;
    res.end_eir = rcs.dbg_eir;
    res.end_esr = rcs.dbg_esr;
    res.end_emr = rcs.dbg_emr;
    res.end_instdone = rcs.dbg_instdone;
    res.end_bbstate = rcs.dbg_bbstate;

    /* 最后验证引擎是否真的在解析命令：塞一条非法头，看 HEAD 是否停住/报错。 */
    uint32_t badcmd[2] = { 0xffffffffu, 0u };
    res.bad_submit = igfx_gen9_rcs_submit(&rcs, badcmd, 2u, 100000u);
    res.bad_head = rcs.last_head;
    igfx_gen9_rcs_sample(&rcs);
    res.bad_excc = rcs.dbg_excc;
    res.bad_eir = rcs.dbg_eir;
    res.bad_esr = rcs.dbg_esr;
    res.bad_mode = rcs.dbg_mi_mode;
    igfx_gen9_rcs_close(&rcs);
    if (res.stage2_submit != 0) {
        *out = res;
        return -6;
    }

    bad = 0u;
    first_bad = UINT32_MAX;
    check_range(mem, 0u, IGFX_GEN9_GPGPU_BUF_COUNT, &res, &bad, &first_bad);
    res.stage2_bad = bad;
    igfx_gen9_gtt_pool_release(display, &pool);
    *out = res;
    return 0;
}
