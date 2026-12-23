"""Read a K01 S3 management feature report without opening either audio stream."""
import argparse
from contextlib import contextmanager
import json
import re
import struct
import sys

VID, PID = 0x303A, 0x8000
REPORT = struct.Struct("<B4sBBBB12s16s16sB10s")
SLOTS = {(1, 0): "factory", (2, 1): "ota_0", (2, 2): "ota_1"}


def decode(data, usb_serial):
    if len(data) != REPORT.size:
        raise ValueError("状态报告长度错误")
    rid, magic, proto, flags, layout, slot, serial, version, model, reset, pad = REPORT.unpack(data)
    if (rid, magic, proto) != (1, b"K01S", 1) or flags & ~31 or pad[0] not in (0, 3) or any(pad[1:]):
        raise ValueError("状态协议不匹配")
    if model != b"S3-ZERO-K01".ljust(16, b"\0"):
        raise ValueError("设备型号不匹配")
    serial = serial.decode("ascii")
    if not re.fullmatch("[0-9A-F]{12}", serial) or serial != usb_serial.upper():
        raise ValueError("状态报告与 USB 序列号不符")
    if (layout, slot) not in SLOTS or (layout == 1 and flags & 4):
        raise ValueError("分区或启动状态无效")
    version = version.rstrip(b"\0").decode("ascii")
    if not re.fullmatch(r"[0-9][A-Za-z0-9._-]{0,14}", version):
        raise ValueError("固件版本无效")
    if pad[0] and (layout != 2 or not re.fullmatch(r"[1-9]\.\d{2}-usb", version)):
        raise ValueError("升级能力与固件布局不符")
    return dict(model="S3-ZERO-K01", serial=serial, firmware=version, layout=layout,
                running=SLOTS[layout, slot], capturing=bool(flags & 1), playing=bool(flags & 2),
                pending_verify=bool(flags & 4), rx_seen=bool(flags & 8), tx_seen=bool(flags & 16),
                reset_reason=reset, usb_update_supported=bool(pad[0] & 1),
                persistence_supported=bool(pad[0] & 2))


@contextmanager
def open_device(hid, serial=None):
    devices = [d for d in hid.enumerate(VID, PID)
               if d.get("usage_page") == 0xFF31 and d.get("usage") == 1
               and d.get("interface_number") in (3, 4) and d.get("serial_number")
               and (serial is None or d["serial_number"].upper() == serial.upper())]
    if not devices:
        raise ValueError("未找到匹配的 K01 管理接口。1.10 只有音频接口。")
    if len(devices) != 1:
        raise ValueError("匹配到多台设备，请用 --serial 指定唯一序列号")
    dev = hid.device()
    dev.open_path(devices[0]["path"])
    try:
        info = decode(bytes(dev.get_feature_report(1, REPORT.size)), devices[0]["serial_number"])
        yield dev, info
    finally:
        dev.close()


def query(hid, serial=None):
    with open_device(hid, serial) as (_, info):
        return info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="12 位 USB 序列号")
    args = parser.parse_args()
    try:
        import hid
    except ImportError:
        parser.error("请安装 hidapi，例如 python -m pip install hidapi")
    try:
        print(json.dumps(query(hid, args.serial), indent=2))
    except (ValueError, OSError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
