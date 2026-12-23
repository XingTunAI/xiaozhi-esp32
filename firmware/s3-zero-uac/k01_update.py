"""Verify a signed local file or HTTPS package and upgrade one K01 via vendor HID."""
import argparse
from pathlib import Path
import time
from urllib.parse import urlsplit
from urllib.request import urlopen

from k01_package import LIMIT, PREFIX, verify, version
from k01_status import open_device
from k01_transfer import BEGIN, DATA, FINISH, CANCEL, RX, VERIFY, RESTART, exchange, session_id, status


def get_package(source):
    if "://" in source:
        if urlsplit(source).scheme != "https":
            raise ValueError("远端升级包必须使用 HTTPS")
        with urlopen(source, timeout=20) as response:
            if urlsplit(response.geturl()).scheme != "https":
                raise ValueError("下载重定向不安全")
            return response.read(LIMIT + PREFIX + 1)
    with Path(source).open("rb") as f:
        return f.read(LIMIT + PREFIX + 1)


def inspect(dev, info, release):
    if not info["usb_update_supported"] or info["layout"] != 2:
        raise ValueError("设备需要先完成受控双分区迁移")
    if info["capturing"] or info["playing"] or info["pending_verify"]:
        raise ValueError("设备正在录放或自检，请稍后重试")
    r = status(dev)
    if r["phase"] in (RX, VERIFY, RESTART) or not r["storage"]:
        raise ValueError("已有任务或参数区不可用")
    if version(r["release"]) != info["firmware"] or release <= r["release"]:
        raise ValueError("设备版本异常或目标并非更新版本")
    return r


def transfer(dev, serial, data, progress):
    sid = session_id()
    exchange(dev, BEGIN, sid, 0, serial.encode())
    try:
        for pos in range(0, len(data), 53):
            exchange(dev, DATA, sid, pos, data[pos:pos+53])
            if pos % (53 * 256) == 0:
                progress(f"已传输 {min(pos + 53, len(data)) * 100 // len(data)}%")
        progress("传输完成，设备正在从 Flash 回读校验")
        exchange(dev, FINISH, sid, len(data))
    except (Exception, KeyboardInterrupt):
        try:
            exchange(dev, CANCEL, sid, 0)
        except (OSError, ValueError):
            pass
        raise


def update(hid, serial, data, *, apply=False, progress=print):
    release, elf = verify(data)
    if not serial:
        raise ValueError("请指定唯一序列号")
    with open_device(hid, serial) as (dev, info):
        old = inspect(dev, info, release)
        progress(f"{info['serial']}  {info['firmware']} ({info['running']}) → {version(release)}")
        if not apply:
            progress("预检通过，未写入设备")
            return
        transfer(dev, info["serial"], data, progress)
    progress("等待同一序列号重新枚举和启动确认")
    deadline = time.monotonic() + 55
    last = "未重新连接"
    while time.monotonic() < deadline:
        time.sleep(.6)
        try:
            with open_device(hid, serial) as (dev, after):
                if after["pending_verify"] or not after["usb_update_supported"]:
                    last = "试运行尚未确认"
                    continue
                new = status(dev)
                if (new["release"] != release or after["firmware"] != version(release)
                        or after["running"] == info["running"] or new["elf"] != elf):
                    last = f"检测到 {after['firmware']}，可能已回滚或仍在重启"
                    continue
                if (not new["storage"] or new["saved"] != old["saved"]
                        or new["mix"] != old["mix"]):
                    raise RuntimeError("新版本已启动，但未确认保存的调音参数")
                if not (after["rx_seen"] and after["tx_seen"]):
                    last = "I²S 未就绪"
                    continue
                progress(f"已确认 {after['firmware']} ({after['running']})，应用标识与参数一致")
                return after
        except (OSError, ValueError) as exc:
            last = str(exc)
    raise TimeoutError(f"未能确认升级成功。{last}")


def main():
    import hid
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", help="本地 .k01 文件或 HTTPS 链接")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--apply", action="store_true", help="写入备用槽并重启，默认仅预检")
    args = parser.parse_args()
    try:
        update(hid, args.serial, get_package(args.package), apply=args.apply,
               progress=lambda x: print(x, flush=True))
    except (ValueError, OSError, RuntimeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
