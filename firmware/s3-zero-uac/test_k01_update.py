"""Offline transport tests, no USB hardware and no local signing key required."""
import hashlib
from unittest import TestCase, mock

from cryptography.hazmat.primitives.asymmetric import ec

import k01_transfer as wire
from k01_package import LIMIT, sign, verify
from k01_update import get_package, inspect, transfer


class TestPackage(TestCase):
    def setUp(self):
        key = ec.generate_private_key(ec.SECP256R1())
        self.key = key.public_key()
        buf = bytearray(1024)
        buf[0], buf[12], buf[23] = 0xe9, 9, 1
        buf[32:36] = bytes.fromhex("3254cdab")
        buf[48:56] = b"1.21-usb"
        buf[80:112] = b"xingtun_k01_uac".ljust(32, b"\0")
        self.data = sign(buf + hashlib.sha256(buf).digest(), key)

    def test_integrity(self):
        self.assertEqual(verify(self.data, self.key)[0], 121)
        for i in (0, 8, 20, 24, 28, 32, 64, 127, 176, -1):
            corrupt = bytearray(self.data)
            corrupt[i] ^= 1
            with self.subTest(i=i), self.assertRaises(ValueError):
                verify(bytes(corrupt), self.key)
        for bad in (b"", self.data[:-1], bytes(LIMIT+129)):
            with self.assertRaises(ValueError):
                verify(bad, self.key)
        with self.assertRaises(ValueError):
            verify(self.data, ec.generate_private_key(ec.SECP256R1()).public_key())
        with self.assertRaises(ValueError):
            get_package("http://localhost/bad.k01")

    def test_preflight(self):
        info = dict(usb_update_supported=True, layout=2, capturing=False,
                    playing=False, pending_verify=False, firmware="1.20-usb")
        with mock.patch("k01_update.status", return_value=dict(release=120, phase=0, storage=True)):
            inspect(None, info, 121)
            for bad in [dict(capturing=True), dict(playing=True), dict(pending_verify=True),
                        dict(layout=1), dict(usb_update_supported=False)]:
                with self.assertRaises(ValueError):
                    inspect(None, info | bad, 121)
            for target in (120, 119):
                with self.assertRaises(ValueError):
                    inspect(None, info, target)

    def test_blocks(self):
        dev = mock.Mock()
        body = bytearray()
        serial = "AABBCCDDEEFF"

        def send(raw):
            report, op, sid, offset, length, data = wire.COMMAND.unpack(raw)
            self.assertEqual(report, 3)
            self.assertEqual(len(body), offset)
            if op == wire.BEGIN:
                self.assertEqual(data[:length], serial.encode())
            elif op == wire.DATA:
                body.extend(data[:length])
            else:
                self.assertEqual(op, wire.FINISH)
            state = wire.RESTART if op == wire.FINISH else wire.RX
            dev.get_feature_report.return_value = wire.RESULT.pack(
                3, b"K01U", 1, state, 0, 1, sid, len(body), 120, bytes(32), 0x1000000, bytes(7))
            return len(raw)
        dev.send_feature_report.side_effect = send
        transfer(dev, serial, self.data, lambda msg: None)
        self.assertEqual(body, self.data)

    def test_cancel_on_failure(self):
        with mock.patch("k01_update.exchange", side_effect=[{}, OSError("unplug"), {}]) as api:
            with self.assertRaises(OSError):
                transfer(None, "AABBCCDDEEFF", self.data, print)
            self.assertEqual(api.call_args.args[1], wire.CANCEL)

    def test_save_ack(self):
        target = dict(serial="AABBCCDDEEFF", revision=2, mic_db=3, speaker_db=-6,
                      mic_mute=True, speaker_mute=False)
        self.assertEqual(wire.saved_word(target), 0x01fa0301)
        with mock.patch("k01_transfer.exchange", return_value=dict(storage=True, saved=0x01fa0301)):
            wire.persist(None, target)
            with self.assertRaises(ValueError):
                wire.persist(None, target | dict(speaker_mute=True))
