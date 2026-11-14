"""host 运行同一控制器状态机；用假端口验证序列、超时与 AUX 隔离。

不替代 guest 硬件验证：这里证明的是状态机不会死等、不会把命令回复
当扫描码、不会在 AUX 字节上伪造按键。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "controller.h"
#include "decode.h"
#include <assert.h>
#include <string.h>

typedef struct fake_port {
    uint8_t status;
    uint8_t data;
    /* 写入命令端口后，下一次读数据端口应得到的字节。 */
    uint8_t reply;
    int has_reply;
    unsigned reads;
    unsigned writes;
    unsigned status_polls;
    /* 让状态端口在若干次轮询内报告 input full。 */
    unsigned input_full_rounds;
    /* 当前待读字节来自 AUX（鼠标），必须被键盘路径拒绝。 */
    int aux;
} fake_port_t;

static int fake_read(uint16_t port, uint8_t *out, void *context)
{
    fake_port_t *fake = context;
    if (port == ONES_PS2_STATUS_PORT) {
        fake->status_polls++;
        if (fake->input_full_rounds) {
            fake->input_full_rounds--;
            fake->status = ONES_PS2_STATUS_INPUT_FULL;
        } else {
            fake->status = 0;
            if (fake->has_reply) {
                fake->status |= ONES_PS2_STATUS_OUTPUT_FULL;
                if (fake->aux) fake->status |= ONES_PS2_STATUS_AUX_DATA;
            }
        }
        *out = fake->status;
        return 0;
    }
    if (port == ONES_PS2_DATA_PORT) {
        fake->reads++;
        if (!fake->has_reply) return -1;
        *out = fake->reply;
        fake->has_reply = 0;
        return 0;
    }
    return -1;
}

static int fake_write(uint16_t port, uint8_t value, void *context)
{
    fake_port_t *fake = context;
    fake->writes++;
    if (port == ONES_PS2_STATUS_PORT) {
        /* 读配置命令：准备一个配置字节回复。 */
        if (value == ONES_PS2_CMD_READ_CONFIG) {
            fake->reply = ONES_PS2_CONFIG_TRANSLATION
                | ONES_PS2_CONFIG_AUX_IRQ;
            fake->has_reply = 1;
            /* 命令回复一律是键盘路径的字节，不带 AUX 标记。 */
            fake->aux = 0;
        }
        return 0;
    }
    if (port == ONES_PS2_DATA_PORT) {
        /* 配置字节写入不是命令，不回 ACK。 */
        if (value == ONES_PS2_DEV_SET_SCAN_SET) {
            fake->reply = ONES_PS2_DEV_ACK;
            fake->has_reply = 1;
            fake->aux = 0;
        } else if (value == 2) {
            fake->reply = ONES_PS2_DEV_ACK;
            fake->has_reply = 1;
            fake->aux = 0;
        } else if (value == ONES_PS2_DEV_ENABLE_SCANNING) {
            fake->reply = ONES_PS2_DEV_ACK;
            fake->has_reply = 1;
            fake->aux = 0;
        }
        return 0;
    }
    return -1;
}

int main(void)
{
    fake_port_t fake = {0};
    ones_ps2_io_ops_t io = {
        .read = fake_read, .write = fake_write, .context = &fake,
    };
    ones_ps2_controller_t controller;

    /* 1. 正常初始化：translation 必须被清掉，键盘 IRQ 必须打开。 */
    assert(ones_ps2_controller_init(&controller, &io) == 0);
    assert((controller.config & ONES_PS2_CONFIG_TRANSLATION) == 0);
    assert((controller.config & ONES_PS2_CONFIG_KBD_IRQ) != 0);
    assert((controller.config & ONES_PS2_CONFIG_AUX_IRQ) == 0);

    /* 2. 无数据时 poll 返回 0，不阻塞。 */
    fake.has_reply = 0;
    uint8_t byte = 0;
    assert(ones_ps2_poll(&controller, &byte) == 0);

    /* 3. 有键盘字节时返回 1 并给出字节。 */
    fake.reply = 0x1c;
    fake.has_reply = 1;
    assert(ones_ps2_poll(&controller, &byte) == 1 && byte == 0x1c);

    /* 4. AUX 字节被拒绝，不得当成扫描码。 */
    fake.reply = 0x1c;
    fake.has_reply = 1;
    fake.aux = 1;
    assert(ones_ps2_poll(&controller, &byte) == -3);
    fake.aux = 0;
    fake.has_reply = 0;

    /* 5. 扫描码经解析器得到按键。 */
    struct ps2_keyboard keyboard = {0};
    struct ps2_key event;
    assert(ps2_key_byte(&keyboard, 0x1c, &event) == 1
        && event.code == 0x1c && event.pressed);

    /* 6. 输入缓冲一直满时，初始化必须失败而不是死等。 */
    fake_port_t stuck = {0};
    stuck.input_full_rounds = 0xffffffffu;
    ones_ps2_io_ops_t stuck_io = {
        .read = fake_read, .write = fake_write, .context = &stuck,
    };
    assert(ones_ps2_controller_init(&controller, &stuck_io) != 0);

    /*
     * 7. 残留字节必须在握手前排空，否则被当成配置字节读走、ACK 校验失步。
     *    config == 0x01 证明配置字节来自命令回复（0x42 清位后），不是 0x1c。
     */
    fake_port_t stale = {0};
    stale.reply = 0x1c;
    stale.has_reply = 1;
    ones_ps2_io_ops_t stale_io = {
        .read = fake_read, .write = fake_write, .context = &stale,
    };
    ones_ps2_controller_t drained = { .io = &stale_io };
    assert(ones_ps2_flush(&drained) == 0);
    assert(stale.reads == 1 && stale.has_reply == 0);
    assert(ones_ps2_controller_init(&controller, &stale_io) == 0);
    assert(controller.config == ONES_PS2_CONFIG_KBD_IRQ);

    /* 8. AUX 残留同样要丢掉：鼠标数据留在缓冲里也会让握手读错字节。 */
    fake_port_t aux_stale = {0};
    aux_stale.reply = 0x1c;
    aux_stale.has_reply = 1;
    aux_stale.aux = 1;
    ones_ps2_io_ops_t aux_stale_io = {
        .read = fake_read, .write = fake_write, .context = &aux_stale,
    };
    ones_ps2_controller_t aux_drained = { .io = &aux_stale_io };
    assert(ones_ps2_flush(&aux_drained) == 0);
    assert(aux_stale.reads == 1 && aux_stale.has_reply == 0);
    assert(ones_ps2_controller_init(&controller, &aux_stale_io) == 0);
    assert(controller.config == ONES_PS2_CONFIG_KBD_IRQ);
    return 0;
}
'''


class Ps2ControllerTests(unittest.TestCase):
    def test_controller_sequence(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(HARNESS)
            for compiler in ("gcc", "clang"):
                binary = root / ("harness-" + compiler)
                subprocess.run(
                    [compiler, "-std=gnu2x", "-O1", "-Wall", "-Wextra", "-Werror",
                     "-I", str(ROOT / "drivers/ps2/src"),
                     str(root / "harness.c"),
                     str(ROOT / "drivers/ps2/src/controller.c"),
                     str(ROOT / "drivers/ps2/src/decode.c"),
                     "-o", str(binary)],
                    check=True, timeout=120)
                subprocess.run([str(binary)], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
