#!/usr/bin/env python3
"""Checks a .upt the way the player's recovery system reads it, without installing it.

    python check_firmware.py r1.upt [another.upt ...]

A .upt is an ISO 9660 image with ota_v0/ inside: ota_update.in, which gives the
size and md5 of each image, and each image cut into 512 KiB chunks. Every
chunk is named after the md5 of the one before it, so a single damaged byte
breaks the chain, and recovery stops there.

Exits with 1 when any file is not whole. Needs nothing but Python 3.
"""

import hashlib
import re
import struct
import sys

SECTOR = 2048
CHUNK = 512 * 1024
MAX_SIZE = {"xImage": 0x500000, "rootfs.squashfs": 0x2D00000}  # the partitions


class Bad(Exception):
    pass


def md5(data):
    return hashlib.md5(data).hexdigest()


class Iso:
    def __init__(self, data):
        self.data = data
        self.root = None
        for sector in range(16, 64):
            block = data[sector * SECTOR:(sector + 1) * SECTOR]
            if block[1:6] != b"CD001":
                raise Bad("not a firmware image")
            if block[0] == 2 and block[88:91] in (b"%/@", b"%/C", b"%/E"):  # Joliet: the full names
                size = struct.unpack_from("<I", block, 80)[0] * SECTOR
                if size > len(data):
                    raise Bad(f"cut short: {len(data)} bytes of {size}")
                self.root = struct.unpack_from("<I", block, 156 + 2)[0], struct.unpack_from("<I", block, 156 + 10)[0]
            if block[0] == 255:
                break
        if not self.root:
            raise Bad("no Joliet names in the image")

    def read(self, where):
        start, size = where
        data = self.data[start * SECTOR:start * SECTOR + size]
        if len(data) != size:
            raise Bad("a file in the image runs past its end")
        return data

    def listing(self, where):
        found, data, at = {}, self.read(where), 0
        while at < len(data):
            length = data[at]
            if length == 0:  # records do not cross sectors
                at = (at // SECTOR + 1) * SECTOR
                continue
            name = data[at + 33:at + 33 + data[at + 32]]
            if name not in (b"\0", b"\1"):
                name = name.decode("utf-16-be", "replace").split(";")[0]
                found[name] = struct.unpack_from("<I", data, at + 2)[0], struct.unpack_from("<I", data, at + 10)[0]
            at += length
        return found


def check(path):
    with open(path, "rb") as f:
        data = f.read()
    print(f"{path}\n  {len(data)} bytes\n  sha256 {hashlib.sha256(data).hexdigest()}")
    iso = Iso(data)
    top = iso.listing(iso.root)
    if "ota_v0" not in top:
        raise Bad("no ota_v0 folder")
    files = iso.listing(top["ota_v0"])
    if "ota_update.in" not in files:
        raise Bad("no ota_update.in")
    text = iso.read(files["ota_update.in"]).decode("ascii", "replace")
    images = re.findall(r"img_name=(\S+)\s+img_size=(\d+)\s+img_md5=([0-9a-f]{32})", text)
    if {name for name, _, _ in images} != set(MAX_SIZE):
        raise Bad("ota_update.in does not list a kernel and a rootfs")

    for name, size, whole in images:
        size = int(size)
        if size > MAX_SIZE[name]:
            raise Bad(f"{name} is {size} bytes, more than its partition holds")
        listing = files.get(f"ota_md5_{name}.{whole}")
        if not listing:
            raise Bad(f"{name}: no list of checksums")
        sums = iso.read(listing).decode("ascii", "replace").split()
        count = (size + CHUNK - 1) // CHUNK
        if len(sums) != count:
            raise Bad(f"{name}: {len(sums)} checksums for {count} chunks")
        previous, image = whole, hashlib.md5()
        for i, wanted in enumerate(sums):
            where = files.get(f"{name}.{i:04d}.{previous}")
            if not where:
                raise Bad(f"{name}: chunk {i + 1} of {count} is missing")
            chunk = iso.read(where)
            if md5(chunk) != wanted:
                raise Bad(f"{name}: chunk {i + 1} of {count} is damaged")
            image.update(chunk)
            previous = wanted
        if image.hexdigest() != whole:
            raise Bad(f"{name}: the whole does not match its checksum")
        print(f"  {name}: {count} chunks, {size} bytes, all good")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    failed = False
    for path in sys.argv[1:]:
        try:
            check(path)
            print("  OK\n")
        except (Bad, OSError, struct.error, IndexError) as error:
            failed = True
            print(f"  BAD: {error or 'the image cannot be read'}\n")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
