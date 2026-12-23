"""Offline ESP-IDF build checks. No USB or serial access."""
import hashlib
import json
import os
from pathlib import Path
import sys
import unittest

from elftools.elf.elffile import ELFFile

sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
from gen_esp32part import PartitionTable

ROOT = Path(__file__).resolve().parent
APP = "xingtun_k01_uac"
# From the exact 1.10 ELF that produced the application in VALIDATION.md.
UAC_SHA = "b3316dd318498aea884a9f8327388c11a1499715aa6752b4fb746b02ed6f4db7"
FACTORY_SHA = "7f00b6c042a89b15b0cac534f82ed988caf29278ff5700b0c511eb1b5bb7c820"


def descriptor(elf, name):
    symbol, = elf.get_section_by_name(".symtab").get_symbol_by_name(name)
    section = elf.get_section(symbol["st_shndx"])
    start = symbol["st_value"] - section["sh_addr"]
    return section.data()[start:start + symbol["st_size"]]


class TestBuild(unittest.TestCase):
    def check_duplex(self, usb):
        # Check the descriptors emitted into the actual ELF, including the AS links.
        chunks = []
        pos = 9
        while pos < len(usb):
            size = usb[pos]
            self.assertGreaterEqual(size, 2)
            chunks.append(usb[pos:pos + size])
            pos += size
        self.assertEqual(pos, len(usb))
        self.assertEqual([d[2:5] for d in chunks if d[1] == 11], [bytes([0, 3, 1])])
        self.assertEqual([tuple(d[2:6]) for d in chunks if d[1] == 4],
                         [(0, 0, 0, 1), (1, 0, 0, 1), (1, 1, 1, 1),
                          (2, 0, 0, 1), (2, 1, 2, 1), (3, 0, 1, 3)])
        entities = chunks[3:11]
        self.assertEqual(int.from_bytes(chunks[2][6:8], "little"), 9 + sum(map(len, entities)))
        self.assertEqual([(d[2], d[3]) for d in entities],
                         [(10, 4), (10, 8), (2, 1), (6, 2), (3, 3), (2, 5), (6, 6), (3, 7)])
        for (source, feature, sink), clock, channels in (
                (entities[2:5], 4, 4), (entities[5:8], 8, 1)):
            self.assertEqual((source[7], source[8], sink[8]), (clock, channels, clock))
            self.assertEqual((feature[4], sink[7]), (source[3], feature[3]))
        self.assertEqual([(d[3], d[10]) for d in chunks[11:] if d[1:3] == b"\x24\x01"],
                         [(3, 4), (5, 1)])
        self.assertEqual([(d[2], d[3], int.from_bytes(d[4:6], "little")) for d in chunks if d[1] == 5],
                         [(129, 5, 136), (2, 5, 66), (130, 17, 4), (131, 3, 64)])

    def check_variant(self, kind, version):
        folder = ROOT / ("build-" + kind)
        preview, ab = kind != "regression", kind in ("ab", "usb")
        config = json.loads((folder / "config/sdkconfig.json").read_text())
        self.assertEqual(config["IDF_TARGET"], "esp32s3")
        self.assertEqual(bool(config.get("BOOTLOADER_APP_ROLLBACK_ENABLE")), ab)
        flash = json.loads((folder / "flasher_args.json").read_text())
        self.assertEqual(flash["flash_settings"]["flash_size"], "4MB")
        images = {int(offset, 0): (folder / name).read_bytes()
                  for offset, name in flash["flash_files"].items()}
        self.assertEqual(set(images), {0, 0x8000, 0x10000} | ({0x3f0000} if ab else set()))
        self.assertLessEqual(len(images[0]), 0x8000)
        self.assertLessEqual(len(images[0x8000]), 4096)
        table = PartitionTable.from_binary(images[0x8000])
        table.verify()
        expected = {"nvs": (1, 2, 0x9000, 0x6000), "phy_init": (1, 1, 0xf000, 0x1000)}
        if ab:
            expected.update(ota_0=(0, 16, 0x10000, 0x1f0000), ota_1=(0, 17, 0x200000, 0x1f0000),
                            otadata=(1, 0, 0x3f0000, 0x2000))
            self.assertEqual(images[0x3f0000], b"\xff" * 8192)
        else:
            expected["factory"] = (0, 0, 0x10000, 0x100000)
            self.assertEqual(hashlib.sha256(images[0x8000]).hexdigest(), FACTORY_SHA)
        self.assertEqual({p.name: (p.type, p.subtype, p.offset, p.size) for p in table}, expected)
        app = images[0x10000]
        self.assertLessEqual(len(app), 0x1f0000 if ab else 0x100000)
        self.assertEqual(app[48:80].rstrip(b"\0"), version.encode())
        self.assertEqual(app[80:112].rstrip(b"\0"), APP.encode())
        self.assertEqual(hashlib.sha256(app[:-32]).digest(), app[-32:])
        with (folder / (APP + ".elf")).open("rb") as stream:
            elf = ELFFile(stream)
            device, usb = descriptor(elf, "device"), descriptor(elf, "config")
            tune = kind in ("tune", "usb")
            bcd = "1201" if tune else "1101" if preview else "1001"
            if kind == "usb":
                bcd = version[2:4] + "0" + version[0]
            self.assertEqual(device[8:14], bytes.fromhex("3a300080" + bcd))
            self.assertEqual(int.from_bytes(usb[2:4], "little"), len(usb))
            duplex = kind == "usb" and version >= "1.24-usb"
            self.assertEqual(usb[4], 5 if preview and not duplex else 4)
            if duplex:
                self.check_duplex(usb)
            else:
                self.assertEqual(hashlib.sha256(usb[9:292]).hexdigest(), UAC_SHA)
            if preview:
                report = bytes.fromhex("0631ff0901a1018501150026ff007508953f0902b102")
                if tune:
                    report += bytes.fromhex("85020903b102")
                if kind == "usb":
                    report += bytes.fromhex("85030904b102")
                report += b"\xc0"
                self.assertEqual(usb[-25:], bytes([9, 4, 3 if duplex else 4]) +
                                 bytes.fromhex("00010300000609211101000122") +
                                 len(report).to_bytes(2, "little") + bytes.fromhex("0705830340000a"))
                self.assertEqual(descriptor(elf, "report"), report)
            else:
                self.assertEqual(len(usb), 292)
        print(kind, len(app), hashlib.sha256(app).hexdigest())

    def test_factory_hid(self):
        self.check_variant("hid", "1.11-hid")

    def test_dual_slot(self):
        self.check_variant("ab", "1.11-ab")

    def test_tune(self):
        self.check_variant("tune", "1.12-tune")

    def test_usb(self):
        tag = json.loads((ROOT / "build-usb/project_description.json").read_text())["project_version"]
        self.assertRegex(tag, r"^[1-9]\.\d{2}-usb$")
        self.check_variant("usb", tag)

    def test_default(self):
        self.check_variant("regression", "1.10")


if __name__ == "__main__":
    unittest.main()
