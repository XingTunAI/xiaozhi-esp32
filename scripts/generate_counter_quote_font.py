"""Reproducible GB2312 customer-name font, 1bpp to fit the existing OTA slot."""
import argparse
from pathlib import Path
from generate_counter_ui import generate_font

parser = argparse.ArgumentParser()
parser.add_argument('--font', type=Path, required=True)
args = parser.parse_args()
chars = {chr(i) for i in range(32, 127)} | {'¥', '·'}
for high in range(0xa1, 0xf8):
    for low in range(0xa1, 0xff):
        try:
            chars.add(bytes([high, low]).decode('gb2312'))
        except UnicodeDecodeError:
            pass
output = Path(__file__).resolve().parents[1] / 'main/boards/waveshare/esp32-p4-wifi6-dev-kit-b/counter_quote_font.c'
print('Bitmap bytes:', generate_font(args.font, output, 24, chars, bpp=1,
                                    symbol='counter_quote_font', trim_blank=True))
