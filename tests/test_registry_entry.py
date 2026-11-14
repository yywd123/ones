"""host 跑设备表项状态机：两段 owner、代际、绑定/解绑、设备消失与重新出现。"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "entry.h"
#include <assert.h>
#include <string.h>

static ones_entry_facts_t facts(uint64_t locator, uint64_t generation,
        uint64_t class_low, uint64_t class_high)
{
    ones_entry_facts_t out;
    memset(&out, 0, sizeof(out));
    out.class_low = class_low;
    out.class_high = class_high;
    out.locator = locator;
    out.source = ONES_ENTRY_SOURCE_ACPI;
    out.generation = generation;
    out.enumerator = 0xAAAA;
    out.range_count = 2;
    out.ranges[0].kind = ONES_ENTRY_RANGE_PIO;
    out.ranges[0].flags = 3;
    out.ranges[0].base = 0x60;
    out.ranges[0].length = 1;
    out.ranges[1].kind = ONES_ENTRY_RANGE_IRQ;
    out.ranges[1].flags = 0;
    out.ranges[1].base = 1;
    out.ranges[1].length = 1;
    return out;
}

#define CLASS_LOW 0x1111u
#define CLASS_HIGH 0x2222u

static void test_publish_and_bind(void)
{
    ones_entry_t table[4];
    ones_entry_table_init(table, 4);
    uint32_t index = 99;
    int lost = 0;
    ones_entry_facts_t f = facts(0x10, 1, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 4, &f, &index, &lost) == ONES_ENTRY_OK);
    assert(index == 0 && lost == 0);
    assert(table[0].state == ONES_ENTRY_STATE_DISCOVERED);
    assert(table[0].facts.generation == 1);
    assert(table[0].facts.range_count == 2);

    /* 驱动自匹配：只有未绑定且 class 相同的表项能被找到。 */
    uint32_t found = 99;
    assert(ones_entry_find_unbound(table, 4, CLASS_LOW, CLASS_HIGH, &found)
        == ONES_ENTRY_OK);
    assert(found == 0);
    assert(ones_entry_find_unbound(table, 4, CLASS_LOW, CLASS_HIGH + 1, &found)
        == ONES_ENTRY_ENOENT);

    /* 代际不符的绑定被拒：驱动必须看过当前事实。 */
    assert(ones_entry_bind(table, 4, 0, 0xD1, 0xE1, 0x1, 0)
        == ONES_ENTRY_ESTALE);
    assert(ones_entry_bind(table, 4, 0, 0xD1, 0xE1, 0x1, 1) == ONES_ENTRY_OK);
    assert(table[0].state == ONES_ENTRY_STATE_BOUND);
    assert(table[0].binding.seen_generation == 1);
    /* 绑定之后不再"未绑定"，自匹配找不到它。 */
    assert(ones_entry_find_unbound(table, 4, CLASS_LOW, CLASS_HIGH, &found)
        == ONES_ENTRY_ENOENT);
    /* 第二个驱动抢同一台设备：EBUSY，而不是各建一行。 */
    assert(ones_entry_bind(table, 4, 0, 0xD2, 0xE2, 0x1, 1) == ONES_ENTRY_EBUSY);

    /* 只有持有会话的驱动能解绑。 */
    assert(ones_entry_unbind(table, 4, 0, 0xE9) == ONES_ENTRY_EPERM);
    assert(ones_entry_unbind(table, 4, 0, 0xE1) == ONES_ENTRY_OK);
    assert(table[0].state == ONES_ENTRY_STATE_DISCOVERED);
    assert(table[0].binding.driver == 0);
}

static void test_regeneration_and_retire(void)
{
    ones_entry_t table[4];
    ones_entry_table_init(table, 4);
    ones_entry_facts_t f = facts(0x20, 3, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 4, &f, NULL, NULL) == ONES_ENTRY_OK);
    assert(ones_entry_bind(table, 4, 0, 0xD1, 0xE1, 0, 3) == ONES_ENTRY_OK);

    /* 同代际重复提交是过期提交，不是更新。 */
    assert(ones_entry_publish(table, 4, &f, NULL, NULL) == ONES_ENTRY_ESTALE);
    ones_entry_facts_t older = facts(0x20, 2, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 4, &older, NULL, NULL) == ONES_ENTRY_ESTALE);

    /* 更高代际重新发现：绑定失效，并且必须被告知（让上层撤销会话）。 */
    int lost = 0;
    ones_entry_facts_t newer = facts(0x20, 4, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 4, &newer, NULL, &lost) == ONES_ENTRY_OK);
    assert(lost == 1);
    assert(table[0].state == ONES_ENTRY_STATE_DISCOVERED);
    assert(table[0].binding.driver == 0);
    assert(table[0].facts.generation == 4);

    /* 设备消失：代际必须匹配，结果 DEAD 且不可绑定。 */
    assert(ones_entry_retire(table, 4, 0, 3) == ONES_ENTRY_ESTALE);
    assert(ones_entry_retire(table, 4, 0, 4) == ONES_ENTRY_OK);
    assert(table[0].state == ONES_ENTRY_STATE_DEAD);
    assert(ones_entry_bind(table, 4, 0, 0xD1, 0xE1, 0, 4) == ONES_ENTRY_ENOENT);
    assert(ones_entry_find_unbound(table, 4, CLASS_LOW, CLASS_HIGH, NULL)
        == ONES_ENTRY_EINVAL);

    /* DEAD 之后设备重新出现：更高代际让它回到 DISCOVERED。 */
    ones_entry_facts_t again = facts(0x20, 5, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 4, &again, NULL, NULL) == ONES_ENTRY_OK);
    assert(table[0].state == ONES_ENTRY_STATE_DISCOVERED);
}

static void test_rejects_bad_facts(void)
{
    ones_entry_t table[2];
    ones_entry_table_init(table, 2);
    /* 没有 class：枚举方没读出身份，不能建表项。 */
    ones_entry_facts_t f = facts(0x30, 1, 0, CLASS_HIGH);
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_EINVAL);
    /* generation 0 不是一次发现。 */
    f = facts(0x30, 0, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_EINVAL);
    /* 未知来源 / 未知范围种类 / 零长范围都拒。 */
    f = facts(0x30, 1, CLASS_LOW, CLASS_HIGH);
    f.source = 9;
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_EINVAL);
    f = facts(0x30, 1, CLASS_LOW, CLASS_HIGH);
    f.ranges[0].kind = 9;
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_EINVAL);
    f = facts(0x30, 1, CLASS_LOW, CLASS_HIGH);
    f.ranges[1].length = 0;
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_EINVAL);
    /* 表满：不静默丢新设备。 */
    f = facts(0x31, 1, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_OK);
    f = facts(0x32, 1, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_OK);
    f = facts(0x33, 1, CLASS_LOW, CLASS_HIGH);
    assert(ones_entry_publish(table, 2, &f, NULL, NULL) == ONES_ENTRY_ENOENT);
}

int main(void)
{
    test_publish_and_bind();
    test_regeneration_and_retire();
    test_rejects_bad_facts();
    return 0;
}
'''


class RegistryEntryTests(unittest.TestCase):
    def test_state_machine(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(HARNESS)
            for compiler in ("gcc", "clang"):
                with self.subTest(compiler=compiler):
                    binary = root / ("registry-" + compiler)
                    compiled = subprocess.run(
                        [compiler, "-std=gnu2x", "-O1", "-Wall", "-Wextra",
                         "-Werror", "-fsanitize=undefined",
                         "-fno-sanitize-recover=all",
                         "-I" + str(ROOT / "registry/src"),
                         str(root / "harness.c"),
                         str(ROOT / "registry/src/entry.c"),
                         "-o", str(binary)],
                        capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    run = subprocess.run([str(binary)], capture_output=True,
                                         text=True)
                    self.assertEqual(run.returncode, 0,
                                     run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
