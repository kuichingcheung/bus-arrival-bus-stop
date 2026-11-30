#!/usr/bin/env python3
"""Rasterise the Traditional Chinese glyphs used by the firmware.

WenQuanYi Micro Hei is Apache-2.0 (dual-licensed, Apache chosen here).
The generated header is what the ESP32 actually draws; built-in TFT fonts
have no CJK coverage.
"""

from __future__ import annotations

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
FONT_PATH = Path("/usr/share/fonts/truetype/wqy/wqy-microhei.ttc")
OUT = ROOT / "include" / "cjk_font.h"
CELL_W = 16
CELL_H = 18
FONT_PX = 16
THRESHOLD = 96
SOURCES = [ROOT / "src" / "main.cpp"]


def collect_codepoints() -> list[int]:
    found: set[int] = set()
    for path in SOURCES:
        text = path.read_text(encoding="utf-8")
        found.update(ord(ch) for ch in text if ord(ch) > 0x7F)
    if not found:
        raise SystemExit("no CJK codepoints found in src/main.cpp")
    return sorted(found)


def render(font: ImageFont.FreeTypeFont, cp: int) -> bytes:
    image = Image.new("L", (CELL_W, CELL_H), 0)
    draw = ImageDraw.Draw(image)
    draw.text((0, 0), chr(cp), font=font, fill=255)
    bbox = image.getbbox()
    if bbox is None:
        raise SystemExit(f"font has no glyph for U+{cp:04X} {chr(cp)}")
    # Fail if ink would be clipped by the fixed cell.
    ink = Image.new("L", (32, 32), 0)
    ImageDraw.Draw(ink).text((0, 0), chr(cp), font=font, fill=255)
    full = ink.getbbox()
    if full and (full[2] > CELL_W or full[3] > CELL_H):
        raise SystemExit(
            f"U+{cp:04X} {chr(cp)} ink {full} does not fit {CELL_W}x{CELL_H}"
        )
    stride = (CELL_W + 7) // 8
    packed = bytearray()
    for y in range(CELL_H):
        for byte_index in range(stride):
            value = 0
            for bit in range(8):
                x = byte_index * 8 + bit
                if x < CELL_W and image.getpixel((x, y)) >= THRESHOLD:
                    value |= 0x80 >> bit
            packed.append(value)
    if not any(packed):
        raise SystemExit(f"U+{cp:04X} {chr(cp)} rasterised empty")
    return bytes(packed)


def write_header(codepoints: list[int], bitmaps: list[bytes]) -> None:
    stride = len(bitmaps[0])
    lines = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        "// 16x18 1-bit glyphs for the strings in src/main.cpp.",
        "// Source face: WenQuanYi Micro Hei (Apache License 2.0),",
        "// which is based on the Droid Sans Fallback family.",
        "// Packed row-major, most significant bit is the leftmost pixel.",
        f"static constexpr int CJK_W = {CELL_W};",
        f"static constexpr int CJK_H = {CELL_H};",
        "static constexpr int CJK_ADVANCE = 16;",
        "static constexpr int CJK_SPACE = 4;",
        f"static constexpr int CJK_COUNT = {len(codepoints)};",
        f"static constexpr int CJK_STRIDE = {stride};",
        "",
        "static const uint16_t CJK_CP[CJK_COUNT] = {",
    ]
    for index in range(0, len(codepoints), 8):
        chunk = ", ".join(f"0x{cp:04X}" for cp in codepoints[index : index + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("static const uint8_t CJK_BITS[CJK_COUNT * CJK_STRIDE] = {")
    blob = b"".join(bitmaps)
    for index in range(0, len(blob), 16):
        chunk = ", ".join(f"0x{byte:02X}" for byte in blob[index : index + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    OUT.write_text("\n".join(lines), encoding="utf-8")


def preview(codepoints: list[int], bitmaps: list[bytes]) -> None:
    lookup = {cp: bmp for cp, bmp in zip(codepoints, bitmaps)}
    stride = (CELL_W + 7) // 8

    def blit(canvas: Image.Image, x: int, y: int, text: str, fill: int) -> int:
        for ch in text:
            if ch == " ":
                x += 4
                continue
            bmp = lookup.get(ord(ch))
            if bmp is None:
                continue
            for row in range(CELL_H):
                for col in range(CELL_W):
                    byte = bmp[row * stride + col // 8]
                    if byte & (0x80 >> (col % 8)):
                        canvas.putpixel((x + col, y + row), fill)
            x += 16
        return x

    width, height = 240, 320
    image = Image.new("RGB", (width, height), (244, 239, 228))
    draw = ImageDraw.Draw(image)
    ascii_font = ImageFont.load_default(size=18)
    small_font = ImageFont.load_default(size=14)
    draw.rectangle((0, 0, width, 38), fill=(12, 52, 84))
    blit(image, 6, 10, "黃金泳灘 巴士班次", (255, 255, 255))
    blit(image, 168, 10, "更新", (255, 255, 255))
    draw.text((204, 12), "22:18", font=small_font, fill=(255, 255, 255))
    rows = [
        ((186, 22, 36), "52X", "九巴 往旺角方向", "22:37", "23:03"),
        ((186, 22, 36), "61M", "九巴 往荔景方向", "22:34", "22:58"),
        ((186, 22, 36), "53", "九巴 往荃灣方向", "22:24", "22:51"),
        ((12, 74, 130), "K51", "港鐵 往富泰方向", "22:30", "22:44"),
        ((12, 74, 130), "K53", "港鐵 往屯門西鐵站方向", "22:37", "22:50"),
        ((12, 74, 130), "K51A", "港鐵 往富泰方向", "", ""),
    ]
    for index, (color, code, label, time_a, time_b) in enumerate(rows):
        y = 38 + index * 47
        bg = (255, 252, 248) if index % 2 == 0 else (244, 239, 228)
        draw.rectangle((0, y, width, y + 46), fill=bg)
        draw.rectangle((0, y, 4, y + 46), fill=color)
        draw.rounded_rectangle((8, y + 2, 54, y + 20), radius=4, fill=color)
        draw.text((14, y + 3), code, font=small_font, fill=(255, 255, 255))
        end = blit(image, 60, y + 2, label, (24, 32, 42))
        if end > width - 2:
            raise SystemExit(f"label overflows: {label} ends at {end}")
        if time_a:
            draw.text((60, y + 22), time_a, font=ascii_font, fill=(24, 32, 42))
            draw.text((158, y + 22), time_b, font=ascii_font, fill=(24, 32, 42))
        else:
            blit(image, 60, y + 24, "暫無資料", (120, 124, 132))
        draw.line((0, y + 46, width, y + 46), fill=(214, 206, 192))
    scaled = image.resize((width * 3, height * 3), Image.Resampling.NEAREST)
    scaled.save("/tmp/ui_mock.png")
    print("wrote /tmp/ui_mock.png")


def main() -> None:
    if not FONT_PATH.exists():
        raise SystemExit(f"missing font {FONT_PATH}")
    font = ImageFont.truetype(str(FONT_PATH), FONT_PX, index=0)
    codepoints = collect_codepoints()
    bitmaps = [render(font, cp) for cp in codepoints]
    write_header(codepoints, bitmaps)
    preview(codepoints, bitmaps)
    print(f"wrote {OUT} ({len(codepoints)} glyphs)")


if __name__ == "__main__":
    sys.exit(main())
