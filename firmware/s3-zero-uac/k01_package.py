"""Signed K01 application packages. The public key is the same one embedded in firmware."""
import hashlib
import hmac
from pathlib import Path
import re
import struct

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec, utils
from cryptography.exceptions import InvalidSignature

PUBLIC = Path(__file__).with_name("main") / "k01_public.h"
HEADER = struct.Struct("<8s12sIII32s")
MAGIC = b"K01OTA1\0"
BOARD = b"S3-ZERO-K01\0"
LIMIT = 0x1f0000
PREFIX = 128


def public_key(path=PUBLIC):
    raw = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", path.read_text("ascii")))
    if len(raw) != 65 or raw[0] != 4:
        raise ValueError("公钥格式无效")
    return ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), raw)


def version(release):
    if not 120 <= release <= 999:
        raise ValueError("版本号超出范围")
    return f"{release // 100}.{release % 100:02d}-usb"


def image_release(app):
    if not 1024 <= len(app) <= LIMIT or app[0] != 0xe9 or app[12:14] != b"\x09\0":
        raise ValueError("镜像大小或芯片不匹配")
    if app[32:36] != bytes.fromhex("3254cdab") or app[80:112] != b"xingtun_k01_uac".ljust(32, b"\0"):
        raise ValueError("应用标识不匹配")
    tag = app[48:80].rstrip(b"\0").decode("ascii")
    if not re.fullmatch(r"[1-9]\.[0-9]{2}-usb", tag):
        raise ValueError("只接受双分区 USB 版应用")
    release = int(tag[0] + tag[2:4])
    if tag != version(release) or app[23] != 1 or hashlib.sha256(app[:-32]).digest() != app[-32:]:
        raise ValueError("应用版本或镜像校验不正确")
    return release


def sign(app, key):
    header = HEADER.pack(MAGIC, BOARD, 2, image_release(app), len(app), hashlib.sha256(app).digest())
    der = key.sign(header, ec.ECDSA(hashes.SHA256()))
    return header + b"".join(n.to_bytes(32, "big") for n in utils.decode_dss_signature(der)) + app


def verify(data, key=None):
    if not PREFIX + 1024 <= len(data) <= LIMIT + PREFIX:
        raise ValueError("升级包大小无效")
    magic, board, layout, release, length, digest = HEADER.unpack_from(data)
    app = data[PREFIX:]
    if (magic, board, layout, length) != (MAGIC, BOARD, 2, len(app)):
        raise ValueError("升级包型号、布局或长度不符")
    der = utils.encode_dss_signature(int.from_bytes(data[64:96], "big"),
                                     int.from_bytes(data[96:128], "big"))
    try:
        (key or public_key()).verify(der, data[:64], ec.ECDSA(hashes.SHA256()))
    except InvalidSignature as exc:
        raise ValueError("签名不匹配") from exc
    if not hmac.compare_digest(hashlib.sha256(app).digest(), digest) or image_release(app) != release:
        raise ValueError("镜像摘要或版本不匹配")
    return release, app[176:208]
