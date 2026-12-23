"""Windows lab signer only. Never distribute the DPAPI key file with a package."""
import argparse
import os
from pathlib import Path

import win32crypt
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

from k01_package import PUBLIC, sign, verify, version, public_key

KEY = Path(os.environ["LOCALAPPDATA"]) / "XingTunAI" / "K01Signing" / "usb-lab-v1.dpapi"


def init():
    if PUBLIC.exists() or KEY.exists():
        raise ValueError("已有签名身份，拒绝覆盖")
    key = ec.generate_private_key(ec.SECP256R1())
    blob = key.private_bytes(serialization.Encoding.DER, serialization.PrivateFormat.PKCS8,
                             serialization.NoEncryption())
    KEY.parent.mkdir(parents=True, exist_ok=True)
    with KEY.open("xb") as f:
        f.write(win32crypt.CryptProtectData(blob, "K01 USB lab", None, None, None, 1))
    raw = key.public_key().public_bytes(serialization.Encoding.X962,
                                        serialization.PublicFormat.UncompressedPoint)
    with PUBLIC.open("x", encoding="ascii") as out:
        out.write("#pragma once\n#include <stdint.h>\n\nstatic const uint8_t trusted_key[] = {\n")
        for i in range(0, len(raw), 12):
            out.write("    " + ", ".join(f"0x{x:02x}" for x in raw[i:i+12]) + ",\n")
        out.write("};\n")
    print("Created local DPAPI lab key and firmware public header")


def package(image, output):
    key = serialization.load_der_private_key(
        win32crypt.CryptUnprotectData(KEY.read_bytes(), None, None, None, 1)[1], password=None)
    if key.public_key().public_numbers() != public_key().public_numbers():
        raise ValueError("签名身份不匹配")
    app = image.read_bytes()
    if key.public_key().public_bytes(serialization.Encoding.X962,
                                    serialization.PublicFormat.UncompressedPoint) not in app:
        raise ValueError("应用没有包含同一把公钥")
    data = sign(app, key)
    release, _ = verify(data)
    with output.open("xb") as f:
        f.write(data)
    print(version(release), len(data), output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--init", action="store_true")
    parser.add_argument("paths", type=Path, nargs="*")
    args = parser.parse_args()
    if args.init and not args.paths:
        init()
    elif not args.init and len(args.paths) == 2:
        package(*args.paths)
    else:
        parser.error("Use --init once, or supply application.bin and new-output.k01")
