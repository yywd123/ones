#pragma once

#include <stdint.h>

/*
 * fb-probe 的 guest 共享页契约：root 写、child 读。
 *
 * 断言放在 child 里而不是 root 里，是因为"共享页"必须真的有第二个消费者：
 * 同一 address space 内一个 memory object 只能映射一次（Kernel 拒绝二次映射，
 * -EBUSY），所以 root 自己的第二个 VA 不是证人，另一个进程才是。
 *
 * 期望值由 root 通过引导页给出：child 不需要知道注入序列是什么，只核对
 * "我看到的这份页面是否等于 root 声称的数字"。
 */

#define FB_CHILD_BOOT_MAGIC UINT64_C(0x4f4e455346424331) /* "ONESFBC1" */
#define FB_STATS_MAGIC UINT64_C(0x4f4e455346425354)      /* "ONESFBST" */

/* child 退出码：0 = 页面与 root 声称的一致；其余为第一个不符的字段。 */
#define FB_CHILD_STATUS_OK 0u
#define FB_CHILD_STATUS_BOOT 1u
#define FB_CHILD_STATUS_MAGIC 2u
#define FB_CHILD_STATUS_MOVES 3u
#define FB_CHILD_STATUS_FRAMES 4u
#define FB_CHILD_STATUS_CURSOR_X 5u
#define FB_CHILD_STATUS_CURSOR_Y 6u
#define FB_CHILD_STATUS_SUM_DX 7u
#define FB_CHILD_STATUS_RESULT 8u
#define FB_CHILD_STATUS_GEOMETRY 9u

typedef struct fb_stats {
    uint64_t magic;
    uint64_t moves;
    uint64_t deliveries;
    uint64_t frames;
    int64_t cursor_x;
    int64_t cursor_y;
    int64_t start_x;
    int64_t start_y;
    int64_t sum_dx;
    int64_t sum_dy;
    int64_t last_dx;
    int64_t last_dy;
    uint64_t width;
    uint64_t height;
    uint64_t bpp;
    uint64_t pitch;
    uint64_t bar_base;
    uint64_t bar_length;
    uint64_t dispi_width;
    uint64_t expect_mouse;
    uint64_t result;
} fb_stats_t;

typedef struct fb_child_boot {
    uint64_t magic;
    /* 统计页在 child 地址空间里的位置。 */
    uint64_t stats_va;
    uint64_t expect_moves;
    uint64_t expect_frames;
    int64_t expect_cursor_x;
    int64_t expect_cursor_y;
    int64_t expect_start_x;
    int64_t expect_sum_dx;
    int64_t expect_sum_dy;
    uint64_t expect_width;
    uint64_t expect_height;
} fb_child_boot_t;
