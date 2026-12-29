#!/usr/bin/env python3
"""Integration tests for P4: common volume discovery (direct/MBR/GPT),
FAT32 & exFAT metadata recovery (normal, deleted, fragmented, NoFatChain),
real mkfs.fat validation, NTFS-on-GPT, and cross-format raw fallback."""
import collections
import hashlib
import io
import json
import pathlib
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

from generate_fixtures import make_jpeg, make_png, mft_record, nonresident_attribute, ntfs_image
from p3_integration import make_docx, make_hwpx, make_pptx, make_xlsx


def sha256_path(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def wrap_mbr(partition_bytes, part_type, start_lba=2048):
    total = start_lba * 512 + len(partition_bytes)
    img = bytearray(total)
    img[start_lba * 512:start_lba * 512 + len(partition_bytes)] = partition_bytes
    struct.pack_into("<B3sB3sII", img, 446, 0, b"\0\0\0", part_type, b"\0\0\0",
                     start_lba, len(partition_bytes) // 512)
    img[510:512] = b"\x55\xaa"
    return bytes(img)


def wrap_gpt(partition_bytes, start_lba=34):
    assert len(partition_bytes) % 512 == 0
    part_sectors = len(partition_bytes) // 512
    total_sectors = start_lba + part_sectors + 34
    img = bytearray(total_sectors * 512)
    img[start_lba * 512:start_lba * 512 + len(partition_bytes)] = partition_bytes
    # Protective MBR
    struct.pack_into("<B3sB3sII", img, 446, 0, b"\0\0\0", 0xee, b"\0\0\0", 1, total_sectors - 1)
    img[510:512] = b"\x55\xaa"

    entries = bytearray(128 * 128)
    basic_guid = bytes([0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
                        0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7])
    entries[0:16] = basic_guid
    entries[16] = 1
    struct.pack_into("<QQ", entries, 32, start_lba, start_lba + part_sectors - 1)
    arr_crc = zlib.crc32(entries) & 0xffffffff

    def write_hdr(my_lba, alt_lba, entry_lba):
        hdr = bytearray(92)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<II", hdr, 8, 0x00010000, 92)
        struct.pack_into("<QQQQ", hdr, 24, my_lba, alt_lba, 34, total_sectors - 34)
        hdr[56] = 0x11
        struct.pack_into("<QIII", hdr, 72, entry_lba, 128, 128, arr_crc)
        hcrc = zlib.crc32(hdr) & 0xffffffff
        struct.pack_into("<I", hdr, 16, hcrc)
        img[my_lba * 512:my_lba * 512 + 92] = hdr
        img[entry_lba * 512:entry_lba * 512 + len(entries)] = entries

    write_hdr(1, total_sectors - 1, 2)
    write_hdr(total_sectors - 1, 1, total_sectors - 33)
    return bytes(img)


def build_fat32_volume(files, *, total_clusters=256, spc=2):
    """Build a deterministic FAT32 volume.
    files: list of dicts {short_name: 11B, data: bytes, clusters: [int], deleted: bool, zero_fat: bool, subdir: bool}
    """
    bps = 512
    cluster_size = bps * spc
    reserved = 32
    fat_sectors = max(8, ((total_clusters + 2) * 4 + bps - 1) // bps)
    data_start_sector = reserved + 2 * fat_sectors
    total_sectors = data_start_sector + total_clusters * spc
    vol = bytearray(total_sectors * bps)

    vol[0:3] = b"\xeb\x58\x90"
    vol[3:11] = b"MSDOS5.0"
    struct.pack_into("<HBHBHHBHHHII", vol, 11, bps, spc, reserved, 2, 0, 0, 0xf8, 0, 63, 255, 0, total_sectors)
    struct.pack_into("<IHHIHH", vol, 36, fat_sectors, 0, 0, 2, 1, 6)
    vol[82:90] = b"FAT32   "
    vol[510:512] = b"\x55\xaa"

    def set_fat(c, val):
        for f in range(2):
            off = (reserved + f * fat_sectors) * bps + c * 4
            struct.pack_into("<I", vol, off, val)

    def cluster_off(c):
        return (data_start_sector + (c - 2) * spc) * bps

    set_fat(0, 0x0ffffff8)
    set_fat(1, 0x0fffffff)
    set_fat(2, 0x0fffffff)  # Root directory cluster 2

    root_pos = cluster_off(2)
    subdir_cluster = None
    subdir_pos = 0

    for item in files:
        if item.get("subdir") and subdir_cluster is None:
            subdir_cluster = 3
            set_fat(subdir_cluster, 0x0fffffff)
            # Add SUBDIR entry in root
            entry = bytearray(32)
            entry[0:11] = b"SUBDIR     "
            entry[11] = 0x10
            struct.pack_into("<H", entry, 20, subdir_cluster >> 16)
            struct.pack_into("<H", entry, 26, subdir_cluster & 0xffff)
            vol[root_pos:root_pos + 32] = entry
            root_pos += 32
            subdir_pos = cluster_off(subdir_cluster)

        data = item["data"]
        clusters = item["clusters"]
        deleted = item.get("deleted", False)
        zero_fat = item.get("zero_fat", False)

        # Write payload into clusters
        rem = memoryview(data)
        for c in clusters:
            take = min(len(rem), cluster_size)
            off = cluster_off(c)
            vol[off:off + take] = rem[:take]
            rem = rem[take:]
        assert len(rem) == 0

        if not zero_fat:
            for i, c in enumerate(clusters):
                set_fat(c, clusters[i + 1] if i + 1 < len(clusters) else 0x0fffffff)

        entry = bytearray(32)
        entry[0:11] = item["short_name"]
        if deleted:
            entry[0] = 0xe5
        entry[11] = 0x20
        struct.pack_into("<H", entry, 20, clusters[0] >> 16)
        struct.pack_into("<H", entry, 26, clusters[0] & 0xffff)
        struct.pack_into("<I", entry, 28, len(data))
        if item.get("subdir"):
            vol[subdir_pos:subdir_pos + 32] = entry
            subdir_pos += 32
        else:
            vol[root_pos:root_pos + 32] = entry
            root_pos += 32

    return vol


def exfat_boot_checksum(eleven_sectors):
    s = 0
    for i, b in enumerate(eleven_sectors):
        if i in (106, 107, 112):
            continue
        s = (((s & 1) << 31) | (s >> 1)) + b
        s &= 0xffffffff
    return s


def exfat_entry_set_checksum(raw_entries):
    s = 0
    for i, b in enumerate(raw_entries):
        if i in (2, 3):
            continue
        s = (((s & 1) << 15) | (s >> 1)) + b
        s &= 0xffff
    return s


def build_exfat_volume(files, *, total_clusters=256, spc_shift=1, corrupt_main_boot=False):
    """Build a deterministic exFAT volume with valid Main + Backup boot checksums."""
    bps = 512
    spc = 1 << spc_shift
    cluster_size = bps * spc
    fat_offset = 24
    fat_length = max(8, ((total_clusters + 2) * 4 + bps - 1) // bps)
    heap_offset = fat_offset + fat_length
    total_sectors = heap_offset + total_clusters * spc
    vol = bytearray(total_sectors * bps)

    def write_boot(start_sector):
        base = start_sector * bps
        vol[base:base + 3] = b"\xeb\x76\x90"
        vol[base + 3:base + 11] = b"EXFAT   "
        struct.pack_into("<QQIIIIII", vol, base + 64, 0, total_sectors, fat_offset, fat_length,
                         heap_offset, total_clusters, 2, 0x12345678)
        vol[base + 108] = 9  # 512 bytes/sector
        vol[base + 109] = spc_shift
        vol[base + 110] = 1
        vol[base + 510:base + 512] = b"\x55\xaa"
        csum = exfat_boot_checksum(vol[base:base + 11 * bps])
        for off in range(0, bps, 4):
            struct.pack_into("<I", vol, base + 11 * bps + off, csum)

    write_boot(0)
    write_boot(12)
    if corrupt_main_boot:
        vol[11 * bps] ^= 0xff

    def set_fat(c, val):
        struct.pack_into("<I", vol, fat_offset * bps + c * 4, val)

    def cluster_off(c):
        return (heap_offset + (c - 2) * spc) * bps

    set_fat(0, 0xfffffff8)
    set_fat(1, 0xffffffff)
    set_fat(2, 0xffffffff)  # Root directory cluster 2

    root_pos = cluster_off(2)
    for item in files:
        data = item["data"]
        clusters = item["clusters"]
        name = item["name"]
        no_fat_chain = item.get("no_fat_chain", False)
        deleted = item.get("deleted", False)
        zero_fat = item.get("zero_fat", False)

        rem = memoryview(data)
        for c in clusters:
            take = min(len(rem), cluster_size)
            off = cluster_off(c)
            vol[off:off + take] = rem[:take]
            rem = rem[take:]
        assert len(rem) == 0

        if not no_fat_chain and not zero_fat:
            for i, c in enumerate(clusters):
                set_fat(c, clusters[i + 1] if i + 1 < len(clusters) else 0xffffffff)

        name_entries = (len(name) + 14) // 15
        sec_count = 1 + name_entries
        raw = bytearray((1 + sec_count) * 32)
        raw[0] = 0x85
        raw[1] = sec_count
        struct.pack_into("<H", raw, 4, 0x20)  # Archive attribute

        raw[32] = 0xc0
        raw[33] = 0x01 | (0x02 if no_fat_chain else 0x00)
        raw[35] = len(name)
        struct.pack_into("<Q", raw, 40, len(data))
        struct.pack_into("<I", raw, 52, clusters[0])
        struct.pack_into("<Q", raw, 56, len(data))

        for nidx in range(name_entries):
            base = (2 + nidx) * 32
            raw[base] = 0xc1
            chunk = name[nidx * 15:(nidx + 1) * 15]
            for ci, ch in enumerate(chunk):
                struct.pack_into("<H", raw, base + 2 + ci * 2, ord(ch))

        csum = exfat_entry_set_checksum(raw)
        struct.pack_into("<H", raw, 2, csum)
        if deleted:
            for e in range(1 + sec_count):
                raw[e * 32] &= 0x7f  # clear InUse bit

        vol[root_pos:root_pos + len(raw)] = raw
        root_pos += len(raw)

    return vol


def main():
    program = str(pathlib.Path(sys.argv[1]).resolve())
    rng = random.Random(20260404)

    with tempfile.TemporaryDirectory(prefix="fileedo-p4-") as temporary:
        root = pathlib.Path(temporary)

        def carve(name, image, expected_items, *, mode="hybrid", code=0, expect_methods=None):
            source = root / f"{name}.img"
            source.write_bytes(image)
            output = root / f"{name}-out"
            report = root / f"{name}.jsonl"
            proc = subprocess.run([program, "--mode", mode, "--output", str(output),
                                   "--report", str(report), str(source)],
                                  capture_output=True, text=True)
            assert proc.returncode == code, (name, proc.returncode, proc.stdout, proc.stderr)
            records = [json.loads(line) for line in report.read_text().splitlines()]
            summary = records[-1]
            if code == 0:
                assert summary["complete"] and summary["errors"] == 0, (name, summary)
            accepted = [r for r in records[:-1] if r["accepted"]]
            assert len(accepted) == summary["accepted"] == len(expected_items), (name, len(accepted), len(expected_items))
            got_pairs = [(r["format"], sha256_path(pathlib.Path(r["output_path"]))) for r in accepted]
            want_pairs = [(fmt, hashlib.sha256(data).hexdigest()) for fmt, data in expected_items]
            assert collections.Counter(got_pairs) == collections.Counter(want_pairs), (name, got_pairs, want_pairs)
            if expect_methods is not None:
                got_methods = collections.Counter((r["format"], r["method"]) for r in accepted)
                assert got_methods == collections.Counter(expect_methods), (name, got_methods, expect_methods)
            return records

        docx_small = make_docx(rng, body_words=120)
        xlsx_small = make_xlsx(rng, row_count=40)
        pptx_small = make_pptx(rng, body_words=120)
        hwpx_small = make_hwpx(rng, body_words=120)
        jpeg = make_jpeg(2500)
        png = make_png()

        # 1. FAT32: active fragmented (reversed), nested subdir, deleted intact chain, deleted zeroed-FAT fallback
        def alloc(start, length, csize=1024):
            n = (length + csize - 1) // csize
            return list(range(start, start + n))

        docx_c = alloc(40, len(docx_small))
        # Reverse the cluster order for docx to force multi-extent FAT32 chain!
        docx_frag = docx_c[:2] + [120 + i for i in range(len(docx_c) - 2)]
        hwpx_c = alloc(80, len(hwpx_small))
        jpeg_c = [150, 140, 160]  # 3 reversed/fragmented clusters for deleted JPEG with intact chain
        png_c = alloc(180, len(png))

        fat32_vol = bytes(build_fat32_volume([
            {"short_name": b"DOC     DOC", "data": docx_small, "clusters": docx_frag, "deleted": False},
            {"short_name": b"HAN     HWP", "data": hwpx_small, "clusters": hwpx_c, "deleted": False, "subdir": True},
            {"short_name": b"DELJPG  JPG", "data": jpeg, "clusters": jpeg_c, "deleted": True, "zero_fat": False},
            {"short_name": b"DELPNG  PNG", "data": png, "clusters": png_c, "deleted": True, "zero_fat": True},
        ]))
        expected_fat = [("docx", docx_small), ("hwpx", hwpx_small), ("jpeg", jpeg), ("png", png)]
        fat_methods = [(fmt, "fat32_metadata") for fmt, _ in expected_fat]

        carve("fat32-direct", fat32_vol, expected_fat, mode="fat32", expect_methods=fat_methods)
        carve("fat32-mbr", wrap_mbr(fat32_vol, 0x0c), expected_fat, mode="fat32", expect_methods=fat_methods)
        carve("fat32-gpt", wrap_gpt(fat32_vol), expected_fat, mode="fs", expect_methods=fat_methods)
        # Hybrid mode must prefer fat32_metadata over raw duplicates
        carve("fat32-hybrid", fat32_vol, expected_fat, mode="hybrid", expect_methods=fat_methods)

        # 2. exFAT: NoFatChain active, FAT-chained fragmented (reversed) active, deleted NoFatChain,
        #    deleted FAT-chained (zeroed-FAT fallback), + Backup Boot Region fallback + MBR/GPT.
        xlsx_c = alloc(20, len(xlsx_small))
        pptx_c_count = (len(pptx_small) + 1023) // 1024
        pptx_frag = [90, 60] + [110 + i for i in range(max(0, pptx_c_count - 2))]
        hwpx_ex_c = alloc(140, len(hwpx_small))
        jpeg_ex_c = alloc(180, len(jpeg))

        exfat_items = [
            {"name": "Budget2026.xlsx", "data": xlsx_small, "clusters": xlsx_c, "no_fat_chain": True},
            {"name": "Slides.pptx", "data": pptx_small, "clusters": pptx_frag, "no_fat_chain": False},
            {"name": "DeletedDoc.hwpx", "data": hwpx_small, "clusters": hwpx_ex_c, "no_fat_chain": True, "deleted": True},
            {"name": "DeletedPic.jpg", "data": jpeg, "clusters": jpeg_ex_c, "no_fat_chain": False, "deleted": True, "zero_fat": True},
        ]
        exfat_vol = bytes(build_exfat_volume(exfat_items))
        expected_exfat = [("xlsx", xlsx_small), ("pptx", pptx_small), ("hwpx", hwpx_small), ("jpeg", jpeg)]
        exfat_methods = [(fmt, "exfat_metadata") for fmt, _ in expected_exfat]

        carve("exfat-direct", exfat_vol, expected_exfat, mode="exfat", expect_methods=exfat_methods)
        carve("exfat-mbr", wrap_mbr(exfat_vol, 0x07), expected_exfat, mode="exfat", expect_methods=exfat_methods)
        carve("exfat-gpt", wrap_gpt(exfat_vol), expected_exfat, mode="fs", expect_methods=exfat_methods)
        carve("exfat-hybrid", exfat_vol, expected_exfat, mode="hybrid", expect_methods=exfat_methods)

        exfat_backup = bytes(build_exfat_volume(exfat_items, corrupt_main_boot=True))
        carve("exfat-backup-boot", exfat_backup, expected_exfat, mode="exfat", expect_methods=exfat_methods)

        # 3. NTFS inside a GPT partition (regression + GPT integration!)
        ntfs_vol = ntfs_image(size=32768)
        tail_clusters = (len(docx_small) - 512 + 511) // 512
        ntfs_vol[4096:4608] = docx_small[:512]
        ntfs_vol[8192:8192 + len(docx_small) - 512] = docx_small[512:]
        ntfs_vol[1536:2560] = mft_record([nonresident_attribute(len(docx_small), [(8, 1), (16, tail_clusters)])])
        carve("ntfs-on-gpt", wrap_gpt(bytes(ntfs_vol)), [("docx", docx_small)],
              mode="ntfs", expect_methods=[("docx", "ntfs_metadata")])

        # 4. Explicit mode mismatch returns exit 1
        carve("mode-fat32-on-exfat", exfat_vol, [], mode="fat32", code=1)
        carve("mode-exfat-on-fat32", fat32_vol, [], mode="exfat", code=1)
        carve("mode-fs-on-raw", b"\x00" * 8192 + jpeg + b"\x00" * 4096, [], mode="fs", code=1)

        # 5. Cross-format & quick-format raw fallback (FAT32<->exFAT, FAT32<->FAT32, exFAT<->exFAT):
        #    New empty filesystem at the front must NOT hide surviving contiguous or 2-fragment old files!
        big_docx = make_docx(rng, body_words=10000)
        big_xlsx = make_xlsx(rng, row_count=3000)
        sp_docx = ((len(big_docx) // 2) // 512) * 512
        sp_xlsx = ((len(big_xlsx) // 2) // 512) * 512
        noise = rng.randbytes(8192)

        def inject_surviving(empty_fs_vol, blob, split, extra_blob, reverse=False):
            buf = bytearray(empty_fs_vol)
            # Place surviving files well past boot/FAT/root region (offset >= 64 KiB)
            cursor = 65536
            if reverse:
                buf[cursor:cursor + len(blob) - split] = blob[split:]
                cursor += ((len(blob) - split + 511) // 512) * 512 + 4096
                buf[cursor:cursor + len(extra_blob)] = extra_blob
                cursor += ((len(extra_blob) + 511) // 512) * 512 + 4096
                buf[cursor:cursor + split] = blob[:split]
            else:
                buf[cursor:cursor + split] = blob[:split]
                cursor += split + 4096
                buf[cursor:cursor + len(noise)] = noise
                cursor += len(noise)
                buf[cursor:cursor + len(extra_blob)] = extra_blob
                cursor += ((len(extra_blob) + 511) // 512) * 512 + 4096
                buf[cursor:cursor + len(blob) - split] = blob[split:]
            return bytes(buf)

        empty_exfat = build_exfat_volume([], total_clusters=512, spc_shift=1)
        empty_fat32 = build_fat32_volume([], total_clusters=512, spc=2)

        # FAT32 -> exFAT (forward 2-fragment DOCX + contiguous HWPX surviving under empty exFAT)
        carve("cross-fat32-to-exfat",
              inject_surviving(empty_exfat, big_docx, sp_docx, hwpx_small, reverse=False),
              [("docx", big_docx), ("hwpx", hwpx_small)],
              mode="hybrid",
              expect_methods=[("docx", "raw_reassembled"), ("hwpx", "raw_contiguous")])

        # exFAT -> FAT32 (reversed 2-fragment XLSX + contiguous PPTX surviving under empty FAT32)
        carve("cross-exfat-to-fat32",
              inject_surviving(empty_fat32, big_xlsx, sp_xlsx, pptx_small, reverse=True),
              [("xlsx", big_xlsx), ("pptx", pptx_small)],
              mode="hybrid",
              expect_methods=[("xlsx", "raw_reassembled"), ("pptx", "raw_contiguous")])

        # FAT32 -> FAT32 & exFAT -> exFAT quick-reformat fallback
        carve("quickfmt-fat32-to-fat32",
              inject_surviving(empty_fat32, big_docx, sp_docx, png, reverse=False),
              [("docx", big_docx), ("png", png)],
              mode="hybrid",
              expect_methods=[("docx", "raw_reassembled"), ("png", "raw_contiguous")])

        carve("quickfmt-exfat-to-exfat",
              inject_surviving(empty_exfat, big_xlsx, sp_xlsx, jpeg, reverse=True),
              [("xlsx", big_xlsx), ("jpeg", jpeg)],
              mode="hybrid",
              expect_methods=[("xlsx", "raw_reassembled"), ("jpeg", "raw_contiguous")])

        # 6. Real OS mkfs.fat -F 32 + mcopy test (when tools are installed)
        mkfs_fat = shutil.which("mkfs.fat")
        mcopy = shutil.which("mcopy")
        if mkfs_fat and mcopy:
            real_img = root / "real-fat32.img"
            real_img.write_bytes(b"\x00" * (36 * 1024 * 1024))
            subprocess.run([mkfs_fat, "-F", "32", "-n", "EDOTEST", str(real_img)],
                           check=True, capture_output=True)
            f_docx = root / "report.docx"
            f_hwpx = root / "korean.hwpx"
            f_docx.write_bytes(docx_small)
            f_hwpx.write_bytes(hwpx_small)
            subprocess.run([mcopy, "-i", str(real_img), str(f_docx), "::report.docx"], check=True)
            subprocess.run([mcopy, "-i", str(real_img), str(f_hwpx), "::korean.hwpx"], check=True)
            carve("real-mkfs-fat32", real_img.read_bytes(),
                  [("docx", docx_small), ("hwpx", hwpx_small)],
                  mode="fat32",
                  expect_methods=[("docx", "fat32_metadata"), ("hwpx", "fat32_metadata")])

    print("All P4 filesystem (FAT32, exFAT, GPT, MBR, cross-format) integration tests passed")


if __name__ == "__main__":
    main()
