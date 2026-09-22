"""Compare emitted 1bpp LVGL fonts by glyph pixels in baseline coordinates."""
import re
import sys
from pathlib import Path


def read_font(path):
    source = Path(path).read_text(encoding='utf-8')
    bitmap_text = source.split('bitmap[]={', 1)[1].split('};', 1)[0]
    bitmap = bytes(int(value, 16) for value in re.findall(r'0x([0-9a-fA-F]{2})', bitmap_text))
    fields = r'\{\.bitmap_index=(\d+),\.adv_w=(\d+),\.box_w=(\d+),\.box_h=(\d+),\.ofs_x=(-?\d+),\.ofs_y=(-?\d+)\}'
    glyphs = []
    for values in re.findall(fields, source):
        index, advance, width, height, x, y = map(int, values)
        pixels = set()
        for row in range(height):
            for col in range(width):
                bit = row * width + col
                if bitmap[index + bit // 8] & (1 << (7 - bit % 8)):
                    pixels.add((x + col, y + height - 1 - row))
        glyphs.append((advance, pixels))
    charset = source.split('unicode_list[]={', 1)[1].split('};', 1)[0]
    return glyphs, charset, len(bitmap)


if __name__ == '__main__':
    before, before_chars, before_size = read_font(sys.argv[1])
    after, after_chars, after_size = read_font(sys.argv[2])
    assert before_chars == after_chars, 'character coverage changed'
    assert before == after, 'glyph pixels or advance changed'
    print(f'{len(before)} glyphs identical; bitmap {before_size} -> {after_size}; saved {before_size-after_size} bytes')
