from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

class QuoteParserTests(unittest.TestCase):
    def test_real_parser_rejects_invalid_amounts_and_text(self):
        cc, cpp = shutil.which('clang'), shutil.which('clang++')
        if not cc or not cpp:
            self.skipTest('clang required')
        root = Path(__file__).resolve().parents[2]
        board = root / 'main/boards/waveshare/esp32-p4-wifi6-dev-kit-b'
        cjson = root / 'managed_components/espressif__cjson/cJSON'
        if 'esp-clang' in cpp:
            result = subprocess.run([cpp, '-std=c++17', '-fsyntax-only', '-I' + str(board), '-I' + str(cjson), str(Path(__file__).with_name('counter_quote_parser_test.cc'))], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return  # Cross compiler: runtime cases are also run on P4 via quote-selftest.
        with tempfile.TemporaryDirectory() as directory:
            obj = str(Path(directory) / 'cjson.o')
            exe = str(Path(directory) / 'quote.exe')
            subprocess.run([cc, '-c', str(cjson / 'cJSON.c'), '-o', obj], check=True, capture_output=True)
            subprocess.run([cpp, '-std=c++17', '-I' + str(board), '-I' + str(cjson), str(Path(__file__).with_name('counter_quote_parser_test.cc')), obj, '-o', exe], check=True, capture_output=True)
            subprocess.run([exe], check=True, capture_output=True)
