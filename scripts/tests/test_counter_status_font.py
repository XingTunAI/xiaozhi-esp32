"""Catch runtime status text added without regenerating the display font."""
from pathlib import Path
import re
import unittest


class CounterStatusFontTests(unittest.TestCase):
    def test_quote_numeric_fonts_cover_all_digits(self):
        board = Path(__file__).resolve().parents[2] / 'main/boards/waveshare/esp32-p4-wifi6-dev-kit-b'
        for size in (24, 44):
            font = (board / f'counter_font_{size}.c').read_text(encoding='utf-8')
            start = int(re.search(r'\.range_start=(\d+)', font)[1])
            included = {chr(start + int(value)) for value in re.search(r'unicode_list\[\]=\{([^}]+)', font)[1].split(',')}
            self.assertTrue(set('0123456789.,-¥ g') <= included)

    def test_recording_status_glyphs_are_packaged(self):
        board = Path(__file__).resolve().parents[2] / 'main/boards/waveshare/esp32-p4-wifi6-dev-kit-b'
        font = (board / 'counter_font_20.c').read_text(encoding='utf-8')
        start = int(re.search(r'\.range_start=(\d+)', font)[1])
        offsets = re.search(r'unicode_list\[\]=\{([^}]+)', font)[1]
        included = {chr(start + int(value)) for value in offsets.split(',')}
        source = '\n'.join((board / name).read_text(encoding='utf-8')
                           for name in ('counter_ui.cc', 'counter_settings.cc'))
        # The quote labels use the independent GB2312 font, not the status subset.
        quote_section = source.split('void CounterUi::UpdateQuoteLabels() {', 1)[1].split('void CounterUi::RenderRecordingControls()', 1)[0]
        quote_font = (board / 'counter_quote_font.c').read_text(encoding='utf-8')
        quote_start = int(re.search(r'\.range_start=(\d+)', quote_font)[1])
        quote_chars = {chr(quote_start + int(value)) for value in re.search(r'unicode_list\[\]=\{([^}]+)', quote_font)[1].split(',')}
        quote_needed = {char for literal in re.findall(r'"(?:[^"\\]|\\.)*"', quote_section) for char in literal if ord(char) >= 128}
        self.assertFalse(quote_needed - quote_chars)
        source = source.replace(quote_section, '')
        literals = re.findall(r'"(?:[^"\\]|\\.)*"', source)
        needed = {char for text in literals for char in text if ord(char) >= 128}
        # Dynamic font updates must retain the existing generated home-page text.
        layout = (board / 'counter_ui_layout.h').read_text(encoding='utf-8')
        for line in layout.splitlines():
            if '&counter_font_20,' in line:
                for literal in re.findall(r'"(?:[^"\\]|\\.)*"', line):
                    needed.update(char for char in literal if ord(char) >= 128)
        self.assertFalse(needed - included, 'Missing screen glyphs: ' + ''.join(sorted(needed - included)))
