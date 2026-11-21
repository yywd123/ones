#!/usr/bin/env python3
"""从 screendump 判读 ones 显存状态面板：坐标、拖尾点数、三个计数。

判据只依赖这一帧本身和"注入序列是 dx=8 重复 N 次"这个外部事实：
光标起点是屏幕中心，每个事件把光标右移 8 像素，所以

    cursor_x == width/2 + 8 * moves

此外三个计数行（ISR 投递 / 指针事件 / 已画帧数）的方块数必须与拖尾点数
自洽。图画错、只画了面板没画光标、或者干脆什么都没画，都会在这里红。
"""
import argparse
import sys
from pathlib import Path

CURSOR = (0xff, 0xff, 0x00)
CURSOR_CORE = (0xff, 0xff, 0xff)
ROWS = [(0x30, 0x60, 0xff), (0x30, 0xff, 0x60), (0xff, 0x30, 0x60)]
PANEL_X, PANEL_Y = 16, 16
PANEL_PAD, BLOCK, STRIDE, ROW_STRIDE = 6, 10, 12, 24
PANEL_MAX_BLOCKS = 40
TRAIL_POINTS = 24


def load(path):
    data = Path(path).read_bytes()
    if not data.startswith(b"P6"):
        raise SystemExit("not a binary PPM")
    fields, cursor = [], 2
    while len(fields) < 3:
        while data[cursor:cursor + 1].isspace():
            cursor += 1
        start = cursor
        while not data[cursor:cursor + 1].isspace():
            cursor += 1
        fields.append(int(data[start:cursor]))
    cursor += 1  # 单个空白字节
    width, height, maximum = fields
    if maximum != 255:
        raise SystemExit("unsupported maxval")
    pixels = data[cursor:cursor + width * height * 3]
    if len(pixels) != width * height * 3:
        raise SystemExit("truncated pixel data")
    return width, height, pixels


def pixel(pixels, width, x, y):
    index = (y * width + x) * 3
    return pixels[index], pixels[index + 1], pixels[index + 2]


def expected_trail(age):
    """与 guest 侧 trail_rgb 同构：rgb = (green << 8) | (green >> 2)，按 PPM 的 RGB 排。"""
    green = 0xe0 - (0xe0 - 0x20) * age // (TRAIL_POINTS - 1)
    value = (green << 8) | (green >> 2)
    return (value >> 16) & 0xff, (value >> 8) & 0xff, value & 0xff


def count_runs(pixels, width, y, colour):
    """在一行里数该颜色的连续片段数（方块之间有空隙）。"""
    runs, inside = 0, False
    for x in range(0, width):
        hit = pixel(pixels, width, x, y) == colour
        if hit and not inside:
            runs += 1
        inside = hit
    return runs


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("frame", type=Path)
    parser.add_argument("--expect-moves", type=int, default=None,
                        help="非 0 时断言指针事件数（红证人用 0）")
    parser.add_argument("--expect-blank", action="store_true",
                        help="红证人：整帧不能出现面板或光标颜色")
    args = parser.parse_args()

    width, height, pixels = load(args.frame)
    print(f"frame: {width}x{height}")
    failures = []

    def check(condition, message):
        print(("PASS  " if condition else "FAIL  ") + message)
        if not condition:
            failures.append(message)

    counts = []
    for row, colour in enumerate(ROWS):
        y = PANEL_Y + PANEL_PAD + row * ROW_STRIDE + BLOCK // 2
        counts.append(count_runs(pixels, width, y, colour))

    if args.expect_blank:
        check(all(count == 0 for count in counts),
              f"no counter blocks drawn (rows={counts})")
        hits = sum(1 for y in range(0, height, 3) for x in range(0, width, 3)
                   if pixel(pixels, width, x, y) == CURSOR)
        check(hits == 0, f"no cursor pixels anywhere (sampled hits={hits})")
        return 0 if not failures else 1

    cursor_hits = [(x, y) for y in range(height) for x in range(width)
                   if pixel(pixels, width, x, y) == CURSOR]
    check(bool(cursor_hits), "cursor cross present")
    if not cursor_hits:
        return 1
    right = max(x for x, _ in cursor_hits)
    # 十字是 15 像素宽：最后一帧的右边缘减 7 就是光标中心。
    cx = right - 7
    left = min(x for x, _ in cursor_hits)
    column = [y for y in range(height) if pixel(pixels, width, cx, y) == CURSOR]
    check(bool(column), f"vertical bar present at x={cx}")
    if not column:
        return 1
    top, bottom = min(column), max(column)
    cy = (top + bottom) // 2
    check((bottom - top + 1) == 15,
          f"vertical bar is 15px tall (got {bottom - top + 1})")
    check(right - left + 1 >= 15,
          f"horizontal band starts at the centre (left={left}, right={right})")
    check(pixel(pixels, width, cx, cy) == CURSOR_CORE,
          f"cursor core is white at ({cx},{cy})")
    start_y = height * 3 // 4
    check(abs(cy - start_y) <= 1,
          f"cursor_y stayed on the start row (start={start_y}, got {cy})")

    moves, frames = counts[1], counts[2]
    check(moves > 0, f"moves blocks = {moves}")
    check(frames == moves, f"frames blocks == moves blocks ({frames} vs {moves})")
    check(counts[0] >= moves,
          f"isr blocks >= moves blocks ({counts[0]} vs {moves})")
    check(cx == width // 2 + 8 * moves,
          f"cursor_x == width/2 + 8*moves ({width // 2} + 8*{moves} = "
          f"{width // 2 + 8 * moves}, got {cx})")

    for age in range(0, min(moves, TRAIL_POINTS) - 1):
        x = cx - 8 * (age + 1)
        got = pixel(pixels, width, x, cy)
        check(got == expected_trail(age),
              f"trail[{age}] at ({x},{cy}) == {expected_trail(age)} (got {got})")

    if args.expect_moves is not None:
        check(moves == args.expect_moves,
              f"moves == {args.expect_moves} (got {moves})")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
