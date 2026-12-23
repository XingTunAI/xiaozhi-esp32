import unittest
from unittest.mock import Mock

from k01_tune import REPORT, tune
from test_k01_status import SERIAL, device, status


class TestTune(unittest.TestCase):
    def setUp(self):
        self.hid = Mock()
        self.hid.enumerate.return_value = [device()]
        self.dev = self.hid.device.return_value
        self.info = status().replace(b"1.11-hid\0", b"1.12-tune")
        self.raw = REPORT.pack(2, b"K01T", 1, 1, -6, -12, 13, SERIAL.encode(), bytes(39))
        self.dev.get_feature_report.side_effect = self.get
        self.dev.send_feature_report.side_effect = self.send

    def get(self, rid, n):
        self.assertEqual(n, 64)
        return self.info if rid == 1 else self.raw

    def send(self, packet):
        parts = list(REPORT.unpack(packet))
        self.assertEqual(parts[6], REPORT.unpack(self.raw)[6])
        parts[6] = (parts[6] + 1) & 0xffffffff
        self.raw = REPORT.pack(*parts)
        return len(packet)

    def test_read_and_no_op(self):
        self.assertEqual(tune(self.hid)["mic_db"], -6)
        self.assertEqual(tune(self.hid, SERIAL, speaker_db=-12)["revision"], 13)
        self.dev.send_feature_report.assert_not_called()

    def test_write_and_preserve(self):
        x = tune(self.hid, SERIAL, speaker_mute=True, speaker_db=-60)
        self.assertEqual(x, dict(serial=SERIAL, revision=14, mic_db=-6, speaker_db=-60,
                                 mic_mute=True, speaker_mute=True))
        x = tune(self.hid, SERIAL, mic_mute=False, mic_db=12)
        self.assertEqual((x["mic_db"], x["mic_mute"], x["speaker_mute"]), (12, False, True))

    def test_guards(self):
        with self.assertRaises(ValueError):
            tune(self.hid, mic_db=1)
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, mic_db=1, expected_revision=12)
        for opts in (dict(mic_db=-25), dict(mic_db=13), dict(speaker_db=1),
                     dict(speaker_db=-61), dict(mic_mute=2), dict(speaker_db=0.5)):
            with self.assertRaises(ValueError):
                tune(self.hid, SERIAL, **opts)
        self.info = status()
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, mic_db=6)
        self.dev.send_feature_report.assert_not_called()

    def test_meeting(self):
        from k01_transfer import saved_word
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, meeting=True)
        self.info = status(layout=2, slot=1).replace(b"1.11-ab\0", b"1.23-usb")[:-10] + b"\3" + bytes(9)
        with unittest.mock.patch("k01_tune.status", return_value=dict(storage=True, saved=0x01f4fa05)):
            with self.assertRaises(ValueError):
                tune(self.hid, SERIAL, meeting=1)
            self.assertFalse(tune(self.hid)["meeting"])
            enabled = tune(self.hid, SERIAL, meeting=True)
            self.assertTrue(enabled["saved"] and enabled["mic_mute"] and enabled["meeting"])
            self.assertEqual(saved_word(enabled), 0x01f4fa05)
            self.assertTrue(tune(self.hid, SERIAL, mic_db=0)["meeting"])
            self.assertFalse(tune(self.hid, SERIAL, meeting=False)["meeting"])

    def scenes(self):
        from k01_transfer import RESULT
        self.info = status(layout=2, slot=2).replace(b"1.11-ab\0", b"1.25-usb")[:-10] + b"\3" + bytes(9)
        self.raw = self.raw[:-39] + b"MIX1" + bytes(35)
        self.saved = RESULT.pack(3, b"K01U", 1, 0, 0, 1, 0, 0, 125, bytes(32), 0x01f4fa01, bytes(7))
        self.dev.get_feature_report.side_effect = lambda i, n: self.saved if i == 3 else self.get(i, n)

    def test_scenes(self):
        self.scenes()
        self.assertTrue(tune(self.hid)["saved"])
        trims = [-6, 6, 1, -1]
        result = tune(self.hid, SERIAL, scene="far", trim_db=trims, presence_db=-3)
        self.assertEqual(self.raw[25:35], b"MIX1" + bytes([250, 6, 1, 255, 2, 253]))
        self.assertTrue(result["meeting"] and result["mic_mute"])
        for scene in ("near", "noisy", "standard"):
            result = tune(self.hid, SERIAL, scene=scene)
            self.assertEqual(result["trim_db"], trims)
            self.assertEqual(result["speaker_db"], -12)
        self.assertFalse(tune(self.hid, SERIAL, meeting=False)["saved"])
        self.saved = self.saved[:-7] + self.raw[29:35] + bytes(1)
        self.assertTrue(tune(self.hid)["saved"])

    def test_mix_guards(self):
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, scene="near")
        self.scenes()
        for opts in (dict(scene="auto"), dict(trim_db=[0]*3), dict(trim_db=[7]*4),
                     dict(presence_db=True), dict(presence_db=-4), dict(scene="near", meeting=False)):
            with self.assertRaises(ValueError):
                tune(self.hid, SERIAL, **opts)
        self.raw = self.raw[:-39] + bytes(39)
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, mic_db=1)
        self.dev.send_feature_report.assert_not_called()

    def test_bad_result(self):
        self.dev.send_feature_report.side_effect = None
        self.dev.send_feature_report.return_value = 63
        with self.assertRaises(OSError):
            tune(self.hid, SERIAL, mic_db=3)
        self.dev.send_feature_report.return_value = 64
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, mic_db=3)
        self.assertEqual(self.dev.close.call_count, 2)

    def test_wrong_serial(self):
        self.raw = self.raw.replace(SERIAL.encode(), b"123456789ABC")
        with self.assertRaises(ValueError):
            tune(self.hid, SERIAL, speaker_db=-6)
        self.dev.send_feature_report.assert_not_called()


if __name__ == "__main__":
    unittest.main()
