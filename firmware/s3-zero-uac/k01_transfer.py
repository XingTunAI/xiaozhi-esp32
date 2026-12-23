"""K01 HID feature report 3. One bounded, acknowledged operation at a time."""
import secrets
import struct
import time

COMMAND = struct.Struct("<BBIIB53s")
RESULT = struct.Struct("<B4sBBBBIII32sI7s")
BEGIN, DATA, FINISH, CANCEL, SAVE = range(1, 6)
IDLE, RX, VERIFY, RESTART, FAILED, SAVED = range(6)
ERRORS = ("正常", "设备忙或参数已变化", "布局或包格式错误", "签名无效", "版本不符",
          "Flash 操作失败", "摘要不符", "接收超时", "NVS 保存失败", "已取消")


def session_id():
    return secrets.randbelow(0xffffffff) + 1


SCENES = ("standard", "near", "far", "noisy")
MIX = struct.Struct("<4bBb")


def decode_mix(data):
    a, b, c, d, scene, presence = MIX.unpack(data)
    if max(map(abs, (a, b, c, d))) > 6 or scene >= len(SCENES) or abs(presence) > 3:
        raise ValueError("四麦微调限 ±6 dB，人声 EQ 限 ±3 dB，请检查场景编号")
    return dict(trim_db=[a, b, c, d], scene=SCENES[scene], presence_db=presence)


def encode_mix(t):
    trims = t.get("trim_db", [0]*4)
    presence = t.get("presence_db", 0)
    scene = t.get("scene", "standard")
    if (not isinstance(trims, (list, tuple)) or len(trims) != 4 or scene not in SCENES
            or any(type(x) is not int or abs(x) > 6 for x in trims)
            or type(presence) is not int or abs(presence) > 3):
        raise ValueError("四麦微调限 ±6 dB，人声 EQ 限 ±3 dB，请检查场景和整数步进")
    return MIX.pack(*trims, SCENES.index(scene), presence)


def matches_saved(t, r):
    return (r["storage"] and r["saved"] == saved_word(t)
            and r.get("mix", bytes(6)) == encode_mix(t))


def status(dev):
    raw = bytes(dev.get_feature_report(3, RESULT.size))
    if len(raw) != 64:
        raise ValueError("管理报告长度错误")
    rid, magic, proto, phase, error, storage, session, offset, release, elf, saved, pad = RESULT.unpack(raw)
    if ((rid, magic, proto) != (3, b"K01U", 1) or phase > SAVED or error >= len(ERRORS)
            or storage > 1 or pad[-1] or (release < 125 and any(pad)) or not 120 <= release <= 999):
        raise ValueError("管理报告格式错误")
    decode_mix(pad[:6])
    return dict(mix=pad[:6], phase=phase, error=error, storage=bool(storage), session=session,
                offset=offset, release=release, elf=elf, saved=saved)


def exchange(dev, op, session, offset, payload=b""):
    if not 0 < session <= 0xffffffff or len(payload) > 53:
        raise ValueError("无效会话或分块")
    raw = COMMAND.pack(3, op, session, offset, len(payload), payload)
    if dev.send_feature_report(raw) != len(raw):
        raise OSError("HID 传输不完整")
    deadline = time.monotonic() + (12 if op == FINISH else 4)
    retry = time.monotonic() + .5
    while True:
        r = status(dev)
        if r["session"] == session:
            if r["phase"] == FAILED:
                if op == CANCEL and r["error"] == 9:
                    return r
                raise ValueError(ERRORS[r["error"]])
            if op == SAVE and r["phase"] == SAVED:
                return r
            if op == BEGIN and r["phase"] == RX and r["offset"] == 0:
                return r
            if op == FINISH and r["phase"] == RESTART and r["offset"] == offset:
                return r
            if op == DATA:
                if r["phase"] != RX or r["offset"] not in (offset, offset + len(payload)):
                    raise ValueError("设备分块偏移异常")
                if r["offset"] > offset:
                    return r
        if time.monotonic() > deadline:
            raise TimeoutError("USB 应答超时，请核对设备状态")
        if op == DATA and time.monotonic() > retry:
            if dev.send_feature_report(raw) != len(raw):
                raise OSError("HID 重试失败")
            retry = time.monotonic() + .5
        time.sleep(.001)


def saved_word(t):
    return (0x01000000 | int(t["mic_mute"]) | (int(t["speaker_mute"]) << 1)
            | (int(t.get("meeting", False)) << 2)
            | ((t["mic_db"] & 255) << 8) | ((t["speaker_db"] & 255) << 16))


def persist(dev, target):
    r = exchange(dev, SAVE, session_id(), target["revision"], target["serial"].encode())
    if not matches_saved(target, r):
        raise ValueError("设备没有确认断电保存")
