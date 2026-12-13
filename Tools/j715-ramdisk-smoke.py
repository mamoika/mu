#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the J715 RAM disk smoke image: GPT + FAT32 with \\EFI\\BOOT\\BOOTAA64.EFI.

The layout is the one j804-winpe-ramdisk.py gives Windows media, so the image
exercises the same Mu path WinPE will take:

  LBA 0        protective MBR
  LBA 1..33    GPT, one Microsoft Basic Data partition, unique GUID
               4E544153-492D-4742-9414-000000000002 (BootRamdiskHelperDxe
               boots exactly that partition)
  LBA 2048..   FAT32, 512-byte clusters (FAT32 needs >= 65525 clusters, so
               the partition is at least ~34 MiB)
                 EFI/BOOT/BOOTAA64.EFI   the application given with --efi
                 J715/MARKER.BIN         4100 bytes, byte i = (i * 31 + 7) & 0xff,
                                         read back by J715RamDiskBootApp
                                         (J715SmokeRecord.h J715_RDK_MARKER_SIZE)

Outputs in --out-dir:
  J715-RDK.img        the disk image (for the FV: AURORA_J715_RAMDISK_IMAGE)
  hdr-J715-RDK.bin    the NTASIRDK v2 header, so the same image can later be
                      appended after the FD (the large-WinPE path)
  MANIFEST-J715-RDK.txt

The FAT32 volume is written here (standard library only, no mtools), byte for
byte reproducible. GPT writing and the final check are j804-winpe-ramdisk.py's
own write_gpt() and check_image(), the mirror of the AppendedRamdisk.h
validators.

usage: j715-ramdisk-smoke.py --efi J715RamDiskBootApp.efi --out-dir DIR [--size-mib 48]
"""

import argparse
import hashlib
import importlib.util
import pathlib
import struct
import sys
import zlib

HERE = pathlib.Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("j804_winpe_ramdisk", HERE / "j804-winpe-ramdisk.py")
j804 = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(j804)

SECTOR = 512
MIB = 1 << 20
NAME = "J715-RDK"
LABEL = "J715RDK"
SERIAL = 0x3531374A                     # "J715"
MARKER_SIZE = 4100
RESERVED_SECTORS = 32
NUM_FATS = 2
# 2026-12-13 00:00:00, fixed so the image is reproducible.
FAT_DATE = ((2026 - 1980) << 9) | (12 << 5) | 13
FAT_TIME = 0
ATTR_DIRECTORY = 0x10
ATTR_ARCHIVE = 0x20
ATTR_VOLUME_ID = 0x08
EOC = 0x0FFFFFFF


def die(msg):
    print(f"j715-ramdisk-smoke: {msg}", file=sys.stderr)
    sys.exit(1)


def marker_bytes():
    return bytes((i * 31 + 7) & 0xFF for i in range(MARKER_SIZE))


def is_short(component):
    stem, dot, ext = component.upper().partition(".")
    return (1 <= len(stem) <= 8 and len(ext) <= 3 and "." not in ext and
            (ext or not dot) and all(c.isalnum() or c in "_-" for c in stem + ext))


def short_name(component):
    stem, _, ext = component.upper().partition(".")
    if not is_short(component):
        die(f"{component!r} is not a plain 8.3 name")
    return (stem.ljust(8) + ext.ljust(3)).encode("ascii")


def lfn_checksum(name11):
    s = 0
    for b in name11:
        s = (((s & 1) << 7) | (s >> 1)) + b & 0xFF
    return s


def names_for(components):
    """Directory entries' names: [(component, short11, needs_lfn)], with
    Windows-style NAME~N.EXT short aliases for long or mixed names."""
    used = set()
    out = []
    for comp in components:
        if is_short(comp):
            s = short_name(comp)
            if s in used:
                die(f"duplicate name {comp!r}")
            used.add(s)
            out.append((comp, s, False))
            continue
        base, dot, ext = comp.rpartition(".") if "." in comp[1:] else (comp, "", "")
        clean = lambda x: "".join(c for c in x.upper() if c.isalnum() or c in "_-")
        base, ext = clean(base) or "X", clean(ext)[:3]
        for n in range(1, 1000):
            tail = f"~{n}"
            s = (base[:8 - len(tail)] + tail).ljust(8).encode() + ext.ljust(3).encode()
            if s not in used:
                break
        used.add(s)
        out.append((comp, s, True))
    return out


def lfn_entries(name, short11):
    """VFAT long-name entries for name, in on-disk order (last part first)."""
    units = list(name.encode("utf-16-le"))
    chars = [name.encode("utf-16-le")[i:i + 2] for i in range(0, len(units), 2)]
    chars.append(b"\0\0")
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    parts = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    if len(parts) > 20:
        die(f"{name!r} is too long")
    csum = lfn_checksum(short11)
    raw = []
    for seq, part in enumerate(parts, 1):
        e = bytearray(32)
        e[0] = seq | (0x40 if seq == len(parts) else 0)
        e[1:11] = b"".join(part[0:5])
        e[11] = 0x0F
        e[13] = csum
        e[14:26] = b"".join(part[5:11])
        e[28:32] = b"".join(part[11:13])
        raw.append(bytes(e))
    return b"".join(reversed(raw))


def dir_entry(name11, attr, cluster, size):
    return struct.pack("<11sBBBHHHHHHHI", name11, attr, 0, 0, FAT_TIME, FAT_DATE, FAT_DATE,
                       cluster >> 16, FAT_TIME, FAT_DATE, cluster & 0xFFFF, size)


def fat32_volume(part_sectors, hidden_sectors, files):
    """Return the FAT32 volume (bytes) holding files: [("A/B/C.EXT", data)]."""
    fat_sectors = 1
    while True:
        clusters = part_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
        needed = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
        if needed <= fat_sectors:
            break
        fat_sectors = needed
    clusters = part_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
    if clusters < 65525:
        die(f"{clusters} clusters: a FAT32 volume needs at least 65525 (use a larger --size-mib)")

    # Directory tree. Every directory takes one 512-byte cluster (16 entries).
    dirs = {"": []}
    for path, _ in files:
        parts = path.split("/")
        for i in range(1, len(parts)):
            d = "/".join(parts[:i])
            if d not in dirs:
                dirs[d] = []
                dirs["/".join(parts[:i - 1])].append(("dir", parts[i - 1], d))
        dirs["/".join(parts[:-1])].append(("file", parts[-1], path))

    fat = [0] * (clusters + 2)
    fat[0] = 0x0FFFFF00 | 0xF8
    fat[1] = EOC
    next_cluster = [2]

    def alloc(count):
        first = next_cluster[0]
        for c in range(first, first + count):
            fat[c] = c + 1
        fat[first + count - 1] = EOC
        next_cluster[0] += count
        return first

    # Entry counts first (LFN entries included), so each directory gets as
    # many clusters as it needs. "." and ".." in subdirectories, label in root.
    dir_names = {d: names_for([name for _, name, _ in entries]) for d, entries in dirs.items()}

    def dir_entry_count(d):
        n = 1 if d == "" else 2
        for comp, s, lfn in dir_names[d]:
            n += 1 + (len(lfn_entries(comp, s)) // 32 if lfn else 0)
        return n

    dir_clusters = {d: max(1, (dir_entry_count(d) * 32 + SECTOR - 1) // SECTOR) for d in dirs}
    dir_cluster = {"": alloc(dir_clusters[""])}     # root directory starts at cluster 2
    for d in sorted(dirs, key=lambda s: (s.count("/"), s)):
        if d:
            dir_cluster[d] = alloc(dir_clusters[d])
    file_cluster = {}
    data = dict(files)
    for path, blob in files:
        file_cluster[path] = alloc(max(1, (len(blob) + SECTOR - 1) // SECTOR))
    if next_cluster[0] > clusters + 2:
        die("files do not fit")

    data_start = RESERVED_SECTORS + NUM_FATS * fat_sectors
    vol = bytearray(part_sectors * SECTOR)

    def cluster_offset(c):
        return (data_start + c - 2) * SECTOR

    for d, entries in dirs.items():
        raw = b""
        if d == "":
            raw += dir_entry(LABEL.ljust(11).encode("ascii"), ATTR_VOLUME_ID, 0, 0)
        else:
            parent = d.rpartition("/")[0]
            raw += dir_entry(b".          ", ATTR_DIRECTORY, dir_cluster[d], 0)
            raw += dir_entry(b"..         ", ATTR_DIRECTORY, dir_cluster[parent] if parent else 0, 0)
        for (kind, name, full), (comp, s, lfn) in zip(entries, dir_names[d]):
            if lfn:
                raw += lfn_entries(comp, s)
            if kind == "dir":
                raw += dir_entry(s, ATTR_DIRECTORY, dir_cluster[full], 0)
            else:
                raw += dir_entry(s, ATTR_ARCHIVE, file_cluster[full], len(data[full]))
        assert len(raw) <= dir_clusters[d] * SECTOR
        off = cluster_offset(dir_cluster[d])
        vol[off:off + len(raw)] = raw
    for path, blob in files:
        off = cluster_offset(file_cluster[path])
        vol[off:off + len(blob)] = blob

    fat_bytes = b"".join(struct.pack("<I", e) for e in fat).ljust(fat_sectors * SECTOR, b"\0")
    for i in range(NUM_FATS):
        off = (RESERVED_SECTORS + i * fat_sectors) * SECTOR
        vol[off:off + len(fat_bytes)] = fat_bytes

    bs = bytearray(SECTOR)
    bs[0:3] = b"\xEB\x58\x90"
    bs[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, 1, RESERVED_SECTORS, NUM_FATS, 0, 0,
                     0xF8, 0, 63, 255, hidden_sectors, part_sectors)
    struct.pack_into("<IHHIHH12sBBBI11s8s", bs, 36, fat_sectors, 0, 0, dir_cluster[""], 1, 6,
                     b"\0" * 12, 0x80, 0, 0x29, SERIAL, LABEL.ljust(11).encode("ascii"),
                     b"FAT32   ")
    bs[510:512] = b"\x55\xAA"

    fsinfo = bytearray(SECTOR)
    struct.pack_into("<I", fsinfo, 0, 0x41615252)
    struct.pack_into("<III", fsinfo, 484, 0x61417272, clusters + 2 - next_cluster[0], next_cluster[0])
    struct.pack_into("<I", fsinfo, 508, 0xAA550000)

    for base in (0, 6):                       # boot sector + FSInfo, then the backup copy
        vol[base * SECTOR:(base + 1) * SECTOR] = bs
        vol[(base + 1) * SECTOR:(base + 2) * SECTOR] = fsinfo
    return bytes(vol), clusters, fat_sectors


def sha256(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--efi", type=pathlib.Path, help="AArch64 UEFI application for EFI/BOOT/BOOTAA64.EFI")
    ap.add_argument("--file", action="append", default=[], metavar="DST=SRC",
                    help="extra file, e.g. EFI/Microsoft/Boot/BCD=/Volumes/X/efi/microsoft/boot/bcd "
                         "(DST=SRC with DST EFI/BOOT/BOOTAA64.EFI replaces --efi)")
    ap.add_argument("--out-dir", required=True, type=pathlib.Path)
    ap.add_argument("--size-mib", type=int, default=48, help="FAT32 partition size (default 48)")
    a = ap.parse_args()

    extra = []
    for spec in a.file:
        if "=" not in spec:
            die(f"--file {spec!r}: use DST=SRC")
        dst, src = spec.split("=", 1)
        extra.append((dst.strip("/").replace("\\", "/"), pathlib.Path(src).read_bytes()))
    boot = [blob for dst, blob in extra if dst.upper() == "EFI/BOOT/BOOTAA64.EFI"]
    if a.efi:
        if boot:
            die("give BOOTAA64.EFI with --efi or --file, not both")
        boot = [a.efi.read_bytes()]
        extra.insert(0, ("EFI/BOOT/BOOTAA64.EFI", boot[0]))
    if len(boot) != 1:
        die("need exactly one EFI/BOOT/BOOTAA64.EFI")
    efi = boot[0]
    if efi[:2] != b"MZ":
        die("BOOTAA64.EFI is not a PE image")
    pe = struct.unpack_from("<I", efi, 0x3C)[0]
    if efi[pe:pe + 4] != b"PE\0\0" or struct.unpack_from("<H", efi, pe + 4)[0] != 0xAA64:
        die("BOOTAA64.EFI is not an AArch64 (0xAA64) PE image")

    files = extra + [("J715/MARKER.BIN", marker_bytes())]
    if len({p.upper() for p, _ in files}) != len(files):
        die("duplicate destination path")
    part_bytes = a.size_mib * MIB
    part_first = j804.PART_START_LBA
    part_sectors = part_bytes // SECTOR
    part_last = part_first + part_sectors - 1
    total_bytes = part_first * SECTOR + part_bytes + MIB

    vol, clusters, fat_sectors = fat32_volume(part_sectors, part_first, files)
    a.out_dir.mkdir(parents=True, exist_ok=True)
    img = a.out_dir / f"{NAME}.img"
    with open(img, "wb") as f:
        f.truncate(total_bytes)
        f.seek(part_first * SECTOR)
        f.write(vol)
    j804.write_gpt(img, total_bytes // SECTOR, part_first, part_last, LABEL)

    size = img.stat().st_size
    crc = j804.crc32_file(img, size)
    hdr = struct.pack("<8sIIQI", j804.HDR_SIGNATURE, j804.HDR_VERSION, j804.HDR_SIZE, size, crc)
    hdr += struct.pack("<I", zlib.crc32(hdr) & 0xFFFFFFFF)
    hdr_path = a.out_dir / f"hdr-{NAME}.bin"
    hdr_path.write_bytes(hdr.ljust(j804.HDR_SIZE, b"\0"))
    chk = j804.check_image(img, hdr_path)

    lines = [
        f"J715 RAM disk smoke image (j715-ramdisk-smoke.py)",
        "",
        f"  {sha256(img)}  {size:>9}  {img.name}",
        f"  {sha256(hdr_path)}  {j804.HDR_SIZE:>9}  {hdr_path.name}",
        f"  GPT partition 1 LBA {part_first}-{part_last}, Basic Data, unique GUID "
        f"{str(j804.PART_GUID).upper()}, label {LABEL}",
        f"  FAT32: {clusters} clusters of 512 bytes, {fat_sectors} sectors per FAT, "
        f"serial {SERIAL:08X}",
        f"  header: NTASIRDK v2, ImageCrc32 {chk['image_crc32']:#010x}, reservation {chk['reservation']:#x}",
        "  host check (j804 check_image, mirror of AppendedRamdisk.h validators): PASS",
        "  files:",
    ]
    for path, blob in files:
        lines.append(f"    {hashlib.sha256(blob).hexdigest()}  {len(blob):>9}  {path}")
    (a.out_dir / f"MANIFEST-{NAME}.txt").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
