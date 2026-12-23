import unittest
from unittest.mock import Mock

from k01_status import decode, query


SERIAL = "AABBCCDDEEFF"


def status(flags=24, layout=1, slot=0):
    return (b"\x01K01S\x01" + bytes((flags, layout, slot)) + SERIAL.encode() +
            (b"1.11-hid" if layout == 1 else b"1.11-ab").ljust(16, b"\0") +
            b"S3-ZERO-K01".ljust(16, b"\0") + b"\x03" + bytes(10))


def device(serial=SERIAL):
    return dict(usage_page=0xFF31, usage=1, interface_number=4,
                serial_number=serial, path=serial.encode())


class TestStatus(unittest.TestCase):
    def test_factory(self):
        item = decode(status(), SERIAL)
        self.assertEqual(item["running"], "factory")
        self.assertEqual(item["firmware"], "1.11-hid")
        self.assertTrue(item["rx_seen"] and item["tx_seen"])
        self.assertFalse(item["usb_update_supported"] or item["playing"] or item["capturing"])

    def test_ab(self):
        for slot in (1, 2):
            item = decode(status(31, 2, slot), SERIAL)
            self.assertEqual(item["running"], f"ota_{slot - 1}")
            self.assertTrue(item["pending_verify"] and item["playing"] and item["capturing"])
            self.assertFalse(item["usb_update_supported"])

    def test_reject_invalid(self):
        for data in [status()[:-1], status() + b"\0", status(4), status(32),
                     status(0, 2, 0), status(0, 1, 1), status(0, 0, 0),
                     status().replace(b"K01S", b"K02S"), status().replace(b"ZERO", b"MINI"),
                     status().replace(b"1.11", b"\0.11"), status()[:-1] + b"\x01"]:
            with self.subTest(data=data), self.assertRaises(ValueError):
                decode(data, SERIAL)
        with self.assertRaises(ValueError):
            decode(status(), "123456789ABC")

    def test_selection(self):
        hid = Mock()
        for candidates in ([], [device(), device("112233445566")],
                           [dict(device(), interface_number=0)], [dict(device(), usage_page=1)]):
            hid.enumerate.return_value = candidates
            with self.assertRaises(ValueError):
                query(hid)
            hid.device.assert_not_called()
        hid.enumerate.return_value = [device(), device("112233445566")]
        handle = hid.device.return_value
        handle.get_feature_report.return_value = list(status())
        self.assertEqual(query(hid, SERIAL.lower())["serial"], SERIAL)
        handle.open_path.assert_called_once_with(SERIAL.encode())
        handle.get_feature_report.assert_called_once_with(1, 64)
        handle.close.assert_called_once()
        handle.send_feature_report.assert_not_called()

    def test_duplex_hid_interface(self):
        hid = Mock()
        hid.enumerate.return_value = [dict(device(), interface_number=3)]
        reply = status(layout=2, slot=1).replace(b"1.11-ab\0", b"1.24-usb")
        hid.device.return_value.get_feature_report.return_value = reply[:-10] + b"\3" + bytes(9)
        self.assertEqual(query(hid, SERIAL)["firmware"], "1.24-usb")
        hid.device.return_value.send_feature_report.assert_not_called()

    def test_disconnect(self):
        hid = Mock()
        hid.enumerate.return_value = [device()]
        hid.device.return_value.get_feature_report.side_effect = OSError("unplug")
        with self.assertRaises(OSError):
            query(hid)
        hid.device.return_value.close.assert_called_once()


if __name__ == "__main__":
    unittest.main()
