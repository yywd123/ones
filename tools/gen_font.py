#!/usr/bin/env python3
"""生成 8x16 点阵字库头文件（ASCII 32..126）。

用法：
    python3 tools/gen_font.py                 # 用系统 DejaVu Sans Mono 渲染
    python3 tools/gen_font.py --bdf gohu.bdf  # 从 BDF 读（想换 gohufont 就这样）

为什么自己生成而不是直接 vendor 一个 .bdf：
显存面板只需要 95 个可打印字符，嵌成 16 字节/字符的 C 数组最省事；
字体的来源与许可证写在生成的头文件里，重跑这个脚本就能得到同一份数据。
"""
import argparse
from pathlib import Path
import sys

WIDTH, HEIGHT = 8, 16
FIRST, LAST = 32, 126


def from_ttf(path, size, baseline):
    from PIL import Image, ImageDraw, ImageFont

    font = ImageFont.truetype(str(path), size)
    glyphs = []
    for code in range(FIRST, LAST + 1):
        image = Image.new("L", (WIDTH, HEIGHT), 0)
        ImageDraw.Draw(image).text((0, baseline), chr(code), font=font, fill=255,
                                   anchor="ls")
        rows = []
        for y in range(HEIGHT):
            byte = 0
            for x in range(WIDTH):
                if image.getpixel((x, y)) >= 96:
                    byte |= 1 << (7 - x)
            rows.append(byte)
        glyphs.append(rows)
    return glyphs


def from_bdf(path):
    """只接受 8 宽的字库；高度不足 16 的（例如 gohufont-14b 是 8x14）底部补空行。"""
    encoding = None
    bitmap = []
    glyphs = {}
    in_bitmap = False
    for line in Path(path).read_text(errors="replace").splitlines():
        if line.startswith("ENCODING "):
            encoding = int(line.split()[1])
        elif line.startswith("SIZE ") or line.startswith("FONTBOUNDINGBOX "):
            pass
        elif line.strip() == "BITMAP":
            in_bitmap, bitmap = True, []
        elif line.strip() == "ENDCHAR":
            in_bitmap = False
            if encoding is not None:
                glyphs[encoding] = bitmap
        elif in_bitmap:
            bitmap.append(line.strip())
    out = []
    for code in range(FIRST, LAST + 1):
        rows = glyphs.get(code, [])
        if len(rows) > HEIGHT:
            raise SystemExit(f"BDF 里 U+{code:04X} 有 {len(rows)} 行，超过 {HEIGHT}")
        rows = rows + ["00"] * (HEIGHT - len(rows))
        packed = []
        for row in rows:
            value = int(row, 16)
            if len(row) * 4 > WIDTH:  # 16 宽的字库要右移掉多余位
                value >>= len(row) * 4 - WIDTH
            packed.append(value & 0xFF)
        out.append(packed)
    return out


def render(glyphs, title, provenance):
    lines = [
        f"/* {title}",
        f" *",
        f" * {provenance}",
        f" * 由 ones/tools/gen_font.py 生成，不要手改；换字体重跑脚本。",
        f" * 每个字符 {HEIGHT} 字节，每字节最高位是左边第一列。",
        " */",
        "#ifndef ONES_FONT8X16_H",
        "#define ONES_FONT8X16_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define ONES_FONT_WIDTH {WIDTH}",
        f"#define ONES_FONT_HEIGHT {HEIGHT}",
        f"#define ONES_FONT_FIRST {FIRST}",
        f"#define ONES_FONT_LAST {LAST}",
        "",
        "static const uint8_t ones_font8x16[] = {",
    ]
    for code, rows in zip(range(FIRST, LAST + 1), glyphs):
        body = ", ".join(f"0x{b:02x}" for b in rows)
        lines.append(f"\t/* {chr(code)!r} */ {body},")
    lines += ["};", "", "#endif", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bdf", type=Path, help="从 BDF 读（例如 gohufont-8x16.bdf）")
    parser.add_argument("--ttf", type=Path,
                        default=Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"))
    parser.add_argument("--size", type=int, default=15, help="TTF 渲染字号")
    parser.add_argument("--baseline", type=int, default=12, help="基线的 y 偏移")
    parser.add_argument("--output", type=Path,
                        default=Path(__file__).resolve().parents[1]
                        / "tests" / "fb_probe" / "src" / "font8x16.h")
    args = parser.parse_args()

    if args.bdf:
        glyphs = from_bdf(args.bdf)
        provenance = (f"来源: {args.bdf.name}（BDF，许可证跟随字库本身）。"
                      "字库高度不足 16 时在底部补空行，宏仍为 8x16。")
        title = "8x16 点阵（BDF 导入）"
    else:
        if not args.ttf.exists():
            sys.exit(f"找不到字体文件 {args.ttf}；用 --ttf 指定，或 --bdf 导入")
        glyphs = from_ttf(args.ttf, args.size, args.baseline)
        provenance = (f"来源: {args.ttf} 以 {args.size}px 渲染，基线 {args.baseline}。"
                      "DejaVu 字体按 Bitstream Vera 许可发布（允许再分发与修改）。")
        title = "8x16 点阵（TTF 渲染）"

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(render(glyphs, title, provenance))
    print(f"{args.output}（{LAST - FIRST + 1} 个字符，{len(glyphs) * HEIGHT} 字节）")


if __name__ == "__main__":
    main()
