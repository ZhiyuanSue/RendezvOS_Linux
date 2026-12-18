#!/usr/bin/env python3
"""
Build a whole-disk FAT32 image (no partition table) from a directory tree.

    python3 script/rootfs/build_disk.py SRC_DIR OUT_IMG [SIZE_MIB]

Used to put user tests on virtio-blk for VFS → vfat → blkdev → virtio.
Host-only; guest read path is servers/fat32/fat32_rofs.c.
"""

from __future__ import annotations

import os
import struct
import sys
from pathlib import Path


BPS = 512
SPC = 8  # 4 KiB clusters
RESERVED = 32
FATS = 2
ROOT_CLUS = 2
ATTR_DIR = 0x10
ATTR_ARC = 0x20
ATTR_LFN = 0x0F
EOC = 0x0FFFFFFF


def _pad(n: int, align: int) -> int:
    return (n + align - 1) // align * align


def _short83(name: str, used: set[str]) -> bytes:
    """Generate a unique 8.3 short name (uppercase ASCII)."""
    stem, dot, ext = name.upper().partition(".")
    stem = "".join(c if c.isalnum() else "_" for c in stem)[:6] or "FILE"
    ext = "".join(c if c.isalnum() else "_" for c in ext)[:3]
    for i in range(1, 1000):
        base = f"{stem[:6]}~{i}"[:8]
        key = f"{base}.{ext}" if ext else base
        if key not in used:
            used.add(key)
            raw = base.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")
            return raw
    raise RuntimeError(f"short name exhausted for {name}")


def _lfn_entries(long_name: str, short83: bytes) -> list[bytes]:
    """Build LFN directory entries (high ordinal first) + checksum."""
    checksum = 0
    for b in short83:
        checksum = ((checksum & 1) << 7) + (checksum >> 1) + b
        checksum &= 0xFF

    # UTF-16LE code units, NUL-terminated, padded with 0xFFFF
    ucs = long_name.encode("utf-16le")
    units = list(struct.unpack("<" + "H" * (len(ucs) // 2), ucs))
    units.append(0)
    while len(units) % 13:
        units.append(0xFFFF)

    slots = []
    total = len(units) // 13
    for seq in range(total, 0, -1):
        chunk = units[(seq - 1) * 13 : seq * 13]
        ord_ = seq
        if seq == total:
            ord_ |= 0x40
        name1 = struct.pack("<5H", *chunk[0:5])
        name2 = struct.pack("<6H", *chunk[5:11])
        name3 = struct.pack("<2H", *chunk[11:13])
        ent = bytes(
            [
                ord_,
                *name1,
                ATTR_LFN,
                0x00,
                checksum,
                *name2,
                0x00,
                0x00,
                *name3,
            ]
        )
        assert len(ent) == 32
        slots.append(ent)
    return slots


def _dir_ent(short83: bytes, attr: int, clus: int, size: int) -> bytes:
    return short83 + bytes(
        [
            attr,
            0,  # NT
            0,  # create tenth
            0,
            0,  # create time
            0,
            0,  # create date
            0,
            0,  # last access
            (clus >> 16) & 0xFF,
            (clus >> 24) & 0xFF,
            0,
            0,  # write time
            0,
            0,  # write date
            clus & 0xFF,
            (clus >> 8) & 0xFF,
            size & 0xFF,
            (size >> 8) & 0xFF,
            (size >> 16) & 0xFF,
            (size >> 24) & 0xFF,
        ]
    )


class FatBuilder:
    def __init__(self, size_mib: int):
        self.nsectors = size_mib * 1024 * 1024 // BPS
        self.bpc = BPS * SPC
        # FAT size: enough entries for data region
        # data_secs ≈ total - reserved - 2*fat
        # Solve: fat_secs = ceil((2 + data_clus) * 4 / BPS)
        # Approximate then grow if needed.
        approx_data = self.nsectors - RESERVED
        approx_clus = max(approx_data // SPC, 16)
        self.fat_secs = _pad(approx_clus * 4, BPS) // BPS
        # refine once
        data_secs = self.nsectors - RESERVED - FATS * self.fat_secs
        nclus = data_secs // SPC
        self.fat_secs = max(self.fat_secs, _pad((nclus + 2) * 4, BPS) // BPS)
        data_secs = self.nsectors - RESERVED - FATS * self.fat_secs
        self.nclus = data_secs // SPC
        if self.nclus < 16:
            raise RuntimeError("image too small for FAT32")

        self.img = bytearray(self.nsectors * BPS)
        self.fat = [0] * (self.nclus + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = EOC
        self.next_clus = ROOT_CLUS
        self._write_bpb()
        # allocate root cluster
        assert self._alloc_cluster() == ROOT_CLUS
        self.dirs: dict[int, bytearray] = {ROOT_CLUS: bytearray()}
        self.used_short: dict[int, set[str]] = {ROOT_CLUS: set()}

    def _write_bpb(self) -> None:
        b = self.img
        b[0:3] = b"\xeb\x58\x90"
        b[3:11] = b"RRENDOS "
        struct.pack_into("<H", b, 11, BPS)
        b[13] = SPC
        struct.pack_into("<H", b, 14, RESERVED)
        b[16] = FATS
        # root entries / fatsz16 = 0 for FAT32
        struct.pack_into("<I", b, 32, self.nsectors)
        struct.pack_into("<I", b, 36, self.fat_secs)
        struct.pack_into("<H", b, 40, 0)  # ext flags
        struct.pack_into("<H", b, 42, 0)  # FSVer
        struct.pack_into("<I", b, 44, ROOT_CLUS)
        struct.pack_into("<H", b, 48, 1)  # FSInfo
        struct.pack_into("<H", b, 50, 6)  # backup boot
        b[66] = 0x29
        struct.pack_into("<I", b, 67, 0x1234ABCD)
        b[71:82] = b"RENDEZVOS  "
        b[82:90] = b"FAT32   "
        b[510] = 0x55
        b[511] = 0xAA
        # minimal FSInfo at sector 1
        fsinfo = memoryview(b)[BPS : 2 * BPS]
        fsinfo[0:4] = b"RRaA"
        fsinfo[484:488] = b"rrAa"
        struct.pack_into("<I", fsinfo, 488, 0xFFFFFFFF)
        struct.pack_into("<I", fsinfo, 492, 0xFFFFFFFF)
        fsinfo[508:512] = b"\x00\x00\x55\xaa"

    def _alloc_cluster(self) -> int:
        c = self.next_clus
        if c >= self.nclus + 2:
            raise RuntimeError("out of clusters")
        self.fat[c] = EOC
        self.next_clus = c + 1
        return c

    def _clus_off(self, clus: int) -> int:
        return (RESERVED + FATS * self.fat_secs + (clus - 2) * SPC) * BPS

    def _chain_write(self, first: int, data: bytes) -> int:
        """Write data into cluster chain starting at first; grow as needed."""
        clus = first
        off = 0
        while off < len(data):
            chunk = data[off : off + self.bpc]
            start = self._clus_off(clus)
            self.img[start : start + len(chunk)] = chunk
            off += len(chunk)
            if off >= len(data):
                self.fat[clus] = EOC
                break
            nxt = self._alloc_cluster()
            self.fat[clus] = nxt
            clus = nxt
        return first

    def _dir_append(self, dir_clus: int, entries: list[bytes]) -> None:
        blob = self.dirs[dir_clus]
        for e in entries:
            blob.extend(e)
        # keep trailing 0x00 terminator room — flushed at end

    def mkdir(self, parent: int, name: str) -> int:
        short = _short83(name, self.used_short[parent])
        clus = self._alloc_cluster()
        self.dirs[clus] = bytearray()
        self.used_short[clus] = set()
        # . and ..
        self._dir_append(
            clus,
            [
                _dir_ent(b".       " + b"   ", ATTR_DIR, clus, 0),
                _dir_ent(
                    b"..      " + b"   ",
                    ATTR_DIR,
                    parent if parent != ROOT_CLUS else 0,
                    0,
                ),
            ],
        )
        ents = _lfn_entries(name, short) + [_dir_ent(short, ATTR_DIR, clus, 0)]
        self._dir_append(parent, ents)
        return clus

    def add_file(self, parent: int, name: str, data: bytes) -> None:
        short = _short83(name, self.used_short[parent])
        if len(data) == 0:
            clus = 0
        else:
            clus = self._alloc_cluster()
            self._chain_write(clus, data)
        ents = _lfn_entries(name, short) + [
            _dir_ent(short, ATTR_ARC, clus, len(data))
        ]
        self._dir_append(parent, ents)

    def add_tree(self, src: Path, parent: int = ROOT_CLUS) -> None:
        for entry in sorted(src.iterdir(), key=lambda p: p.name.lower()):
            if entry.name.startswith("."):
                continue
            if entry.is_dir():
                child = self.mkdir(parent, entry.name)
                self.add_tree(entry, child)
            elif entry.is_file():
                self.add_file(parent, entry.name, entry.read_bytes())

    def finalize(self) -> bytes:
        # flush directories into image (cluster chains)
        for clus, blob in self.dirs.items():
            # directory must end with a 0x00 entry; pad to cluster
            data = bytearray(blob)
            data.append(0x00)
            while len(data) % self.bpc:
                data.append(0x00)
            # may need more than one cluster
            self.fat[clus] = EOC
            # free the pre-allocated single EOC and rewrite chain
            self._chain_write(clus, bytes(data))

        # write FATs
        fat_bytes = bytearray((self.nclus + 2) * 4)
        for i, v in enumerate(self.fat):
            struct.pack_into("<I", fat_bytes, i * 4, v)
        # pad fat region
        need = self.fat_secs * BPS
        if len(fat_bytes) < need:
            fat_bytes.extend(b"\x00" * (need - len(fat_bytes)))
        else:
            fat_bytes = fat_bytes[:need]
        fat_off = RESERVED * BPS
        for f in range(FATS):
            off = fat_off + f * need
            self.img[off : off + need] = fat_bytes
        return bytes(self.img)


def main() -> int:
    if len(sys.argv) not in (3, 4):
        print(
            "Usage: build_disk.py SRC_DIR OUT_IMG [SIZE_MIB]",
            file=sys.stderr,
        )
        return 2
    src = Path(sys.argv[1])
    out = Path(sys.argv[2])
    size_mib = int(sys.argv[3]) if len(sys.argv) == 4 else 64
    if not src.is_dir():
        print(f"ERROR: source dir missing: {src}", file=sys.stderr)
        return 1

    builder = FatBuilder(size_mib)
    builder.add_tree(src)
    img = builder.finalize()
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(img)
    print(f"Wrote FAT32 image {out} ({len(img)} bytes) from {src}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
