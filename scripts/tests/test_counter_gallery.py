from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class CounterGalleryTests(unittest.TestCase):
    def test_parser_compile_time_security_cases_and_default_assets(self):
        compiler = shutil.which('clang++')
        if not compiler:
            self.skipTest('clang++ required')
        root = Path(__file__).resolve().parents[2]
        board = root / 'main/boards/waveshare/esp32-p4-wifi6-dev-kit-b'
        source = Path(__file__).with_name('counter_gallery_format_test.cc')
        subprocess.run([compiler, '-std=c++17', '-fsyntax-only', '-I' + str(board), str(source)],
                       check=True, capture_output=True)
        # Compile-time evaluation runs the actual firmware JPEG parser on each shipped JPEG.
        # Only marker segments through SOF0 are needed; preserve EOI for header validation.
        assets = root.parent.parent / 'xingtun-counter-miniapp/assets/gallery'
        self.assertEqual(len(list(assets.glob('*.jpg'))), 3, 'Default gallery assets are missing')
        for asset in assets.glob('*.jpg'):
            data = asset.read_bytes()
            marker = data.index(b'\xff\xc0')
            end = marker + 2 + int.from_bytes(data[marker + 2:marker + 4], 'big')
            header = data[:end] + b'\xff\xd9'
            with tempfile.TemporaryDirectory() as folder:
                generated = Path(folder) / 'asset.cc'
                generated.write_text('#include "counter_gallery_format.h"\n'
                    + 'constexpr uint8_t image[] = {' + ','.join(map(str, header)) + '};\n'
                    + 'static_assert(counter_gallery::ValidJpeg(image, sizeof(image)));\n')
                subprocess.run([compiler, '-std=c++17', '-fsyntax-only', '-I' + str(board), str(generated)],
                               check=True, capture_output=True)
