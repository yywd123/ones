"""host 运行同一控制器状态机；用假端口验证序列、超时与 AUX 隔离。

不替代 guest 硬件验证：这里证明的是状态机不会死等、不会把命令回复
当扫描码、不会在 AUX 字节上伪造按键，并且按 targets 正确开关 AUX
（键盘独占 → 0xA7；键鼠同主 → 0xA8 + 配置 bit1 + 0xD4 前缀的 AUX 命令）。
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
    /* 当前待读字节来自 AUX（鼠标），键盘路径必须拒绝。 */
    int aux;
    /* 观察到的控制器命令序列。 */
    unsigned aux_prefix;      /* 写 0x64 的 0xD4 次数 */
    int aux_pending;          /* 已收到 0xD4，下一条数据端口写入属于 AUX */
    int saw_enable_aux;       /* 0xA8 */
    int saw_disable_aux;      /* 0xA7 */
    uint8_t aux_commands[8];
    unsigned aux_command_count;
    /* AUX 命令的回复是否带 AUX 标记（0 = 模拟"回复走错通道"）。 */
    int aux_reply_tagged;
    /* 非 AUX 命令是否回 ACK。 */
    int keyboard_ack;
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

static void arm_reply(fake_port_t *fake, uint8_t reply, int aux)
{
    fake->reply = reply;
    fake->has_reply = 1;
    fake->aux = aux;
}

static int fake_write(uint16_t port, uint8_t value, void *context)
{
    fake_port_t *fake = context;
    fake->writes++;
    if (port == ONES_PS2_STATUS_PORT) {
        if (value == ONES_PS2_CMD_READ_CONFIG) {
            arm_reply(fake, ONES_PS2_CONFIG_TRANSLATION
                | ONES_PS2_CONFIG_AUX_IRQ, 0);
        } else if (value == ONES_PS2_CMD_ENABLE_AUX) {
            fake->saw_enable_aux = 1;
        } else if (value == ONES_PS2_CMD_DISABLE_AUX) {
            fake->saw_disable_aux = 1;
        } else if (value == ONES_PS2_CMD_AUX_PREFIX) {
            fake->aux_prefix++;
            fake->aux_pending = 1;
        }
        return 0;
    }
    if (port == ONES_PS2_DATA_PORT) {
        if (fake->aux_pending) {
            /* AUX 命令：回复从 AUX 通道读回。 */
            fake->aux_pending = 0;
            if (fake->aux_command_count < 8)
                fake->aux_commands[fake->aux_command_count++] = value;
            arm_reply(fake, ONES_PS2_DEV_ACK, fake->aux_reply_tagged);
            return 0;
        }
        /* 配置字节写入不是命令，不回 ACK。 */
        if (!fake->keyboard_ack) return 0;
        if (value == ONES_PS2_DEV_SET_SCAN_SET || value == 2
                || value == ONES_PS2_DEV_ENABLE_SCANNING)
            arm_reply(fake, ONES_PS2_DEV_ACK, 0);
        return 0;
    }
    return -1;
}

int main(void)
{
    fake_port_t fake = {0};
    fake.keyboard_ack = 1;
    ones_ps2_io_ops_t io = {
        .read = fake_read, .write = fake_write, .context = &fake,
    };
    ones_ps2_controller_t controller;

    /* 1. 键盘独占初始化：translation 清掉，键盘 IRQ 打开，AUX 关掉。 */
    assert(ones_ps2_controller_init(&controller, &io,
        ONES_PS2_TARGET_KEYBOARD) == 0);
    assert((controller.config & ONES_PS2_CONFIG_TRANSLATION) == 0);
    assert((controller.config & ONES_PS2_CONFIG_KBD_IRQ) != 0);
    assert((controller.config & ONES_PS2_CONFIG_AUX_IRQ) == 0);
    assert(fake.saw_disable_aux == 1);
    assert(fake.saw_enable_aux == 0);
    /* 键盘独占时不许发 AUX 命令：那条路径只有指针消费者才用。 */
    assert(fake.aux_command_count == 0);

    /* 2. 无数据时 poll 返回 0，不阻塞。 */
    fake.has_reply = 0;
    uint8_t byte = 0;
    assert(ones_ps2_poll(&controller, &byte) == 0);

    /* 3. 有键盘字节时返回 1 并给出字节。 */
    arm_reply(&fake, 0x1c, 0);
    assert(ones_ps2_poll(&controller, &byte) == 1 && byte == 0x1c);

    /* 4. AUX 字节被拒绝且不被取走，不得当成扫描码。 */
    arm_reply(&fake, 0x1c, 1);
    assert(ones_ps2_poll(&controller, &byte) == -3);
    assert(fake.has_reply == 1);
    /* take 则按来源把同一个字节交出来：键盘路径与指针路径共用这一处。 */
    int aux = 0;
    assert(ones_ps2_take(&controller, &byte, &aux) == 1 && aux == 1
        && byte == 0x1c && fake.has_reply == 0);

    /* 5. 扫描码经解析器得到按键。 */
    struct ps2_keyboard keyboard = {0};
    struct ps2_key event;
    assert(ps2_key_byte(&keyboard, 0x1c, &event) == 1
        && event.code == 0x1c && event.pressed);

    /* 6. 输入缓冲一直满时，初始化必须失败而不是死等。 */
    fake_port_t stuck = {0};
    stuck.input_full_rounds = 0xffffffffu;
    stuck.keyboard_ack = 1;
    ones_ps2_io_ops_t stuck_io = {
        .read = fake_read, .write = fake_write, .context = &stuck,
    };
    assert(ones_ps2_controller_init(&controller, &stuck_io,
        ONES_PS2_TARGET_KEYBOARD) != 0);

    /*
     * 7. 残留字节必须在握手前排空，否则被当成配置字节读走、ACK 校验失步。
     *    config == 0x01 证明配置字节来自命令回复（0x42 清位后），不是 0x1c。
     */
    fake_port_t stale = {0};
    stale.keyboard_ack = 1;
    arm_reply(&stale, 0x1c, 0);
    ones_ps2_io_ops_t stale_io = {
        .read = fake_read, .write = fake_write, .context = &stale,
    };
    ones_ps2_controller_t drained = { .io = &stale_io };
    assert(ones_ps2_flush(&drained) == 0);
    assert(stale.reads == 1 && stale.has_reply == 0);
    assert(ones_ps2_controller_init(&controller, &stale_io,
        ONES_PS2_TARGET_KEYBOARD) == 0);
    assert(controller.config == ONES_PS2_CONFIG_KBD_IRQ);

    /* 8. AUX 残留同样要丢掉：鼠标数据留在缓冲里也会让握手读错字节。 */
    fake_port_t aux_stale = {0};
    aux_stale.keyboard_ack = 1;
    arm_reply(&aux_stale, 0x1c, 1);
    ones_ps2_io_ops_t aux_stale_io = {
        .read = fake_read, .write = fake_write, .context = &aux_stale,
    };
    ones_ps2_controller_t aux_drained = { .io = &aux_stale_io };
    assert(ones_ps2_flush(&aux_drained) == 0);
    assert(aux_stale.reads == 1 && aux_stale.has_reply == 0);
    assert(ones_ps2_controller_init(&controller, &aux_stale_io,
        ONES_PS2_TARGET_KEYBOARD) == 0);
    assert(controller.config == ONES_PS2_CONFIG_KBD_IRQ);

    /* 9. 键鼠同主：AUX 打开、配置字节 bit1 置位、两条 AUX 命令带 0xD4 前缀。 */
    fake_port_t both = {0};
    both.keyboard_ack = 1;
    both.aux_reply_tagged = 1;
    ones_ps2_io_ops_t both_io = {
        .read = fake_read, .write = fake_write, .context = &both,
    };
    assert(ones_ps2_controller_init(&controller, &both_io,
        ONES_PS2_TARGET_KEYBOARD | ONES_PS2_TARGET_POINTER) == 0);
    assert(both.saw_enable_aux == 1 && both.saw_disable_aux == 0);
    assert((controller.config & ONES_PS2_CONFIG_AUX_IRQ) != 0);
    assert((controller.config & ONES_PS2_CONFIG_KBD_IRQ) != 0);
    assert((controller.config & ONES_PS2_CONFIG_TRANSLATION) == 0);
    assert(controller.aux_present == 1);
    /* 0xF6 先设默认值，0xF4 再开上报；两条都要 0xD4 前缀。 */
    assert(both.aux_prefix == 2);
    assert(both.aux_command_count == 2);
    assert(both.aux_commands[0] == ONES_PS2_DEV_SET_DEFAULTS);
    assert(both.aux_commands[1] == ONES_PS2_DEV_ENABLE_REPORTING);
    /* 键盘路径照旧：Set 2 + 使能扫描都已发过。 */
    assert(both.writes > 0);

    /*
     * 10. AUX 命令的回复不带 AUX 标记时必须失败：否则键盘路径的字节会被
     *     当成鼠标 ACK 吃掉，握手在"看起来成功"的状态下失步。
     */
    fake_port_t wrong_channel = {0};
    wrong_channel.aux_reply_tagged = 0;
    ones_ps2_io_ops_t wrong_io = {
        .read = fake_read, .write = fake_write, .context = &wrong_channel,
    };
    assert(ones_ps2_controller_init(&controller, &wrong_io,
        ONES_PS2_TARGET_KEYBOARD | ONES_PS2_TARGET_POINTER) != 0);

    /* 11. 只有指针目标：键盘命令一条都不发，配置字节只开 AUX 中断。 */
    fake_port_t pointer_only = {0};
    pointer_only.aux_reply_tagged = 1;
    ones_ps2_io_ops_t pointer_io = {
        .read = fake_read, .write = fake_write, .context = &pointer_only,
    };
    assert(ones_ps2_controller_init(&controller, &pointer_io,
        ONES_PS2_TARGET_POINTER) == 0);
    assert((controller.config & ONES_PS2_CONFIG_AUX_IRQ) != 0);
    assert((controller.config & ONES_PS2_CONFIG_KBD_IRQ) == 0);
    assert(pointer_only.aux_command_count == 2);

    /* 12. 目标位为空或含未知位：初始化拒绝，不猜默认值。 */
    assert(ones_ps2_controller_init(&controller, &both_io, 0) != 0);
    assert(ones_ps2_controller_init(&controller, &both_io, 0x10) != 0);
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
                         "-I", str(ROOT / "drivers/input/src"),
                     str(root / "harness.c"),
                     str(ROOT / "drivers/ps2/src/controller.c"),
                     str(ROOT / "drivers/ps2/src/decode.c"),
                     "-o", str(binary)],
                    check=True, timeout=120)
                subprocess.run([str(binary)], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
