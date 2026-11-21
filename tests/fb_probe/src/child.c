/*
 * fb-probe 的共享页消费者：只读统计页，核对 root 写进去的坐标/帧数。
 *
 * 它不碰显存、不碰端口、不持任何 grant —— 唯一目的就是证明那页统计确实
 * 被另一个 address space 看见，而不是 probe 的自言自语。
 */
#include <stdint.h>

#include <zero/experimental/execution.h>
#include <zero/runtime.h>

#include "fb_probe_boot.h"

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused)
{
    (void)unused;
    const volatile fb_child_boot_t *boot =
        (const volatile fb_child_boot_t *)boot_va;
    uint64_t status = FB_CHILD_STATUS_BOOT;
    if (boot && boot->magic == FB_CHILD_BOOT_MAGIC && boot->stats_va) {
        const volatile fb_stats_t *stats =
            (const volatile fb_stats_t *)boot->stats_va;
        status = FB_CHILD_STATUS_MAGIC;
        if (stats->magic == FB_STATS_MAGIC) {
            status = FB_CHILD_STATUS_MOVES;
            if (stats->moves == boot->expect_moves) {
                status = FB_CHILD_STATUS_FRAMES;
                if (stats->frames == boot->expect_frames) {
                    status = FB_CHILD_STATUS_CURSOR_X;
                    if (stats->cursor_x == boot->expect_cursor_x) {
                        status = FB_CHILD_STATUS_CURSOR_Y;
                        if (stats->cursor_y == boot->expect_cursor_y) {
                            status = FB_CHILD_STATUS_SUM_DX;
                            if (stats->sum_dx == boot->expect_sum_dx
                                && stats->sum_dy == boot->expect_sum_dy) {
                                status = FB_CHILD_STATUS_GEOMETRY;
                                if (stats->width == boot->expect_width
                                    && stats->height
                                        == boot->expect_height) {
                                    status = FB_CHILD_STATUS_RESULT;
                                    if (stats->result == 1)
                                        status = FB_CHILD_STATUS_OK;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    process_exit(status);
    __builtin_trap();
}
