"""K01 HID control. Read by default, require exact serial for changes or persistent saves."""
import argparse
import json
import struct

from k01_status import open_device
from k01_transfer import SCENES, decode_mix, encode_mix, matches_saved, persist, status

REPORT = struct.Struct("<B4sBBbbI12s39s")


def validate(mic, speaker):
    if type(mic) is not int or not -24 <= mic <= 12:
        raise ValueError("麦克风数字增益范围为 -24 到 +12 dB，步进 1 dB")
    if type(speaker) is not int or not -60 <= speaker <= 0:
        raise ValueError("扬声器调节范围为 -60 到 0 dB，步进 1 dB")


def read(dev, serial, supports_meeting=False, scenes=False):
    raw = bytes(dev.get_feature_report(2, REPORT.size))
    if len(raw) != REPORT.size:
        raise ValueError("调音报告长度错误")
    rid, magic, proto, flags, mic, speaker, revision, sn, pad = REPORT.unpack(raw)
    if ((rid, magic, proto) != (2, b"K01T", 1) or flags > (7 if supports_meeting else 3)
            or (pad[:4] != b'MIX1' or any(pad[10:]) if scenes else any(pad)) or sn != serial.encode()):
        raise ValueError("调音报告或设备序列号不匹配")
    validate(mic, speaker)
    result = dict(serial=serial, revision=revision, mic_db=mic, speaker_db=speaker,
                  mic_mute=bool(flags & 1), speaker_mute=bool(flags & 2))
    if supports_meeting:
        result["meeting"] = bool(flags & 4)
    if scenes:
        result.update(decode_mix(pad[4:10]))
    return result


def tune(hid, serial=None, *, mic_db=None, speaker_db=None, mic_mute=None, speaker_mute=None,
         meeting=None, scene=None, trim_db=None, presence_db=None,
         expected_revision=None, save=False):
    if scene is not None:
        if meeting is False:
            raise ValueError("选择场景时请勿同时关闭会议处理")
        meeting = True
    if isinstance(trim_db, tuple):
        trim_db = list(trim_db)
    updates = {k: v for k, v in dict(mic_db=mic_db, speaker_db=speaker_db,
                                      mic_mute=mic_mute, speaker_mute=speaker_mute,
                                      meeting=meeting, scene=scene, trim_db=trim_db,
                                      presence_db=presence_db).items()
               if v is not None}
    if (updates or save) and not serial:
        raise ValueError("写入前必须用 --serial 指定设备")
    if any(type(v) is not bool for k, v in updates.items() if k.endswith("_mute")):
        raise ValueError("静音参数无效")
    with open_device(hid, serial) as (dev, info):
        supported = info["persistence_supported"]
        if info["pending_verify"] or not (supported or
                (info["firmware"] == "1.12-tune" and info["running"] == "factory")):
            raise ValueError("当前固件不支持调音或正在自检")
        if save and (not supported or info["capturing"] or info["playing"]):
            raise ValueError("保存需要支持断电保存的固件，并先停止录放")
        sn = info["serial"]
        supports_meeting = supported and info["firmware"] >= "1.23-usb"
        if meeting is not None and (not supports_meeting or type(meeting) is not bool):
            raise ValueError("会议模式需要 1.23-usb 及以上版本和有效开关")
        scenes = supported and info["firmware"] >= "1.25-usb"
        if not scenes and any(k in updates for k in ("scene", "trim_db", "presence_db")):
            raise ValueError("内置场景、四麦微调和人声 EQ 需要 1.25-usb 或更新版本")
        current = read(dev, sn, supports_meeting, scenes)
        if expected_revision is not None and current["revision"] != expected_revision:
            raise ValueError("设备参数已变化，请重新读取再调节")
        target = dict(current, **updates)
        validate(target["mic_db"], target["speaker_db"])
        pad = b"MIX1" + encode_mix(target) + bytes(29) if scenes else bytes(39)
        if current != target:
            flags = int(target["mic_mute"]) | (int(target["speaker_mute"]) << 1)
            flags |= int(target.get("meeting", False)) << 2
            packet = REPORT.pack(2, b"K01T", 1, flags, target["mic_db"], target["speaker_db"],
                                 current["revision"], sn.encode(), pad)
            if dev.send_feature_report(packet) != len(packet):
                raise OSError("调音数据发送不完整，请重新读取设备状态")
            target["revision"] = (current["revision"] + 1) & 0xffffffff
            if read(dev, sn, supports_meeting, scenes) != target:
                raise ValueError("调音回读不一致，可能有其他程序在调音，请重新查询")
        if save:
            persist(dev, target)
        if supported:
            r = status(dev)
            target.update(firmware=info["firmware"], storage_ready=r["storage"],
                          saved=matches_saved(target, r))
        return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial")
    parser.add_argument("--meeting", action=argparse.BooleanOptionalAction,
                        help="开启会议降噪与人声增强，--no-meeting 切回原声")
    parser.add_argument("--scene", choices=SCENES, help="启用会议处理并切换标准、近讲、远讲或嘈杂场景")
    parser.add_argument("--trim-db", type=int, nargs=4, metavar=("MIC1", "MIC2", "MIC3", "MIC4"))
    parser.add_argument("--presence-db", type=int, help="会议人声清晰度 EQ，-3 至 +3 dB")
    parser.add_argument("--save", action="store_true", help="同时断电保存，下次上电自动恢复")
    parser.add_argument("--mic-db", type=int, help="四路数字增益，-24 至 +12 dB")
    parser.add_argument("--speaker-db", type=int, help="扬声器相对音量，-60 至 0 dB")
    for name in ("mic", "speaker"):
        parser.add_argument("--" + name + "-mute", action=argparse.BooleanOptionalAction)
    opts = parser.parse_args()
    try:
        import hid
        print(json.dumps(tune(hid, **vars(opts)), indent=2))
    except ImportError:
        parser.error("请安装 hidapi")
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
