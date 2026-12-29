#!/usr/bin/env python3
"""Independent two-fragment ZIP/ZIP64 reassembly integration tests for P2."""
import collections
import hashlib
import io
import json
import pathlib
import random
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

from generate_fixtures import make_jpeg, make_png


def number(value, width):
    return value.to_bytes(width, "little")


def build_zip(entries, *, wide=False, comment=b"", reverse_directory=False):
    """Independent ZIP/ZIP64 writer."""
    local = bytearray()
    directory = []
    for item in entries:
        name = item.get("name", b"entry")
        data = item.get("data", b"hello" * 100)
        method = item.get("method", 8)
        descriptor = item.get("descriptor", False)
        signed = item.get("signed", True)
        known = item.get("known", False)
        extra_pad = item.get("extra_pad", b"")
        compressor = zlib.compressobj(wbits=-15)
        packed = data if method == 0 else compressor.compress(data) + compressor.flush()
        crc = zlib.crc32(data)
        flags = 8 if descriptor else 0
        version = 45 if wide else (20 if method == 8 else 10)
        offset = len(local)
        local_sizes = (len(data), len(packed)) if not descriptor or known else (0, 0)
        extra = struct.pack("<HHQQ", 1, 16, *local_sizes) if wide else b""
        if extra_pad:
            extra += struct.pack("<HH", 0xBEEF, len(extra_pad)) + extra_pad
        local += struct.pack("<IHHHHHIIIHH", 0x04034B50, version, flags, method, 0, 0,
                             crc if not descriptor or known else 0,
                             0xFFFFFFFF if wide else local_sizes[1],
                             0xFFFFFFFF if wide else local_sizes[0], len(name), len(extra))
        local += name + extra + packed
        if descriptor:
            if signed:
                local += b"PK\x07\x08"
            local += number(crc, 4) + number(len(packed), 8 if wide else 4) + number(len(data), 8 if wide else 4)
        cd_extra = struct.pack("<HHQQQ", 1, 24, len(data), len(packed), offset) if wide else b""
        directory.append(struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, version, version,
                                     flags, method, 0, 0, crc,
                                     0xFFFFFFFF if wide else len(packed),
                                     0xFFFFFFFF if wide else len(data), len(name), len(cd_extra), 0,
                                     0, 0, 0, 0xFFFFFFFF if wide else offset) + name + cd_extra)
    directory_offset = len(local)
    local += b"".join(reversed(directory) if reverse_directory else directory)
    directory_size = len(local) - directory_offset
    if wide:
        zip64_offset = len(local)
        local += struct.pack("<IQHHIIQQQQ", 0x06064B50, 44, 45, 45, 0, 0,
                             len(entries), len(entries), directory_size, directory_offset)
        local += struct.pack("<IIQI", 0x07064B50, 0, zip64_offset, 1)
    local += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0,
                         0xFFFF if wide else len(entries), 0xFFFF if wide else len(entries),
                         0xFFFFFFFF if wide else directory_size,
                         0xFFFFFFFF if wide else directory_offset, len(comment)) + comment
    return bytes(local)


def sha256_path(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def make_compressible(rng, size):
    # Pseudo-random text/binary mix so Deflate output spans many 512-byte sectors.
    chunk = bytearray(size)
    alphabet = b"abcdefghijklmnopqrstuvwxyz0123456789_-/\n"
    for i in range(size):
        chunk[i] = rng.randrange(256) if (i % 5 == 0) else alphabet[(i * 7 + (i >> 3)) % len(alphabet)]
    return bytes(chunk)


def fragment_forward(data, split, *, prefix=4096, gap=b"\x00" * 8192, suffix=4096):
    return (b"\x11" * prefix) + data[:split] + gap + data[split:] + (b"\x22" * suffix)


def fragment_reverse(data, split, *, prefix=4096, gap=b"\x00" * 8192, suffix=4096):
    return (b"\x33" * prefix) + data[split:] + gap + data[:split] + (b"\x44" * suffix)


def main():
    program = str(pathlib.Path(sys.argv[1]).resolve())
    rng = random.Random(20261229)

    with tempfile.TemporaryDirectory(prefix="fileedo-p2-") as temporary:
        root = pathlib.Path(temporary)

        def carve(name, image, expected=(), options=(), code=0, expect_reassembled=0, stop_reason=None):
            source = root / f"{name}.img"
            source.write_bytes(image)
            before = sha256_path(source)
            output = root / f"{name}-out"
            report = root / f"{name}.jsonl"
            proc = subprocess.run([program, "--mode", "raw", "--output", str(output),
                                   "--report", str(report), *options, str(source)],
                                  capture_output=True, text=True)
            assert proc.returncode == code, (name, proc.returncode, proc.stdout, proc.stderr)
            assert sha256_path(source) == before, name
            records = [json.loads(line) for line in report.read_text().splitlines()]
            summary = records[-1]
            recovered = list(output.iterdir()) if output.exists() else []
            assert all(not p.name.endswith(".tmp") for p in recovered), name
            assert collections.Counter(sha256_path(p) for p in recovered) == collections.Counter(
                hashlib.sha256(d).hexdigest() for d in expected), (name, len(recovered), len(expected))
            accepted = [r for r in records[:-1] if r["accepted"]]
            assert len(accepted) == summary["accepted"] == len(expected), name
            assert summary["complete"] == (code == 0), name
            assert summary["errors"] == 0, name
            reassembled = [r for r in accepted if r["method"] == "raw_reassembled"]
            assert len(reassembled) == expect_reassembled, (name, len(reassembled), expect_reassembled)
            for r in reassembled:
                assert r["format"] == "zip" and r["validation"] == "valid", name
                assert len(r["extents"]) == 2, name
                assert r["byte_count"] == r["validated_length"], name
                assert sum(e["length"] for e in r["extents"]) == r["byte_count"], name
                assert not r["skipped"] and r["stop_reason"] == "", name
            if stop_reason is not None:
                assert summary["stop_reason"] == stop_reason, (name, summary["stop_reason"], stop_reason)
            return records

        payload_a = make_compressible(rng, 220000)
        payload_b = make_compressible(rng, 90000)
        jpeg = make_jpeg(256)
        png = make_png()
        small_zip = build_zip([{"name": b"in_gap.txt", "data": b"gap zip payload" * 50, "method": 8}])

        # 1. Forward split inside Deflate compressed payload (single entry) + other files in gap.
        deflate_single = build_zip([{"name": b"doc.bin", "data": payload_a, "method": 8}],
                                   comment=b"tail with fake PK\x05\x06 bytes")
        assert len(deflate_single) > 65536
        gap_with_files = b"\x00" * 1024 + jpeg + b"\x00" * 1024 + png + b"\x00" * 1024 + small_zip + b"\x00" * 1024
        carve("deflate-forward-gap-files",
              fragment_forward(deflate_single, 32768, gap=gap_with_files),
              [deflate_single, jpeg, png, small_zip],
              expect_reassembled=1)

        # 2. Reverse split inside Deflate compressed payload (Frag2 physically before Frag1) + JPEG in gap.
        carve("deflate-reverse-gap-jpeg",
              fragment_reverse(deflate_single, 49152, gap=b"\x00" * 512 + jpeg + b"\x00" * 512),
              [deflate_single, jpeg],
              expect_reassembled=1)

        # 3. Forward and reverse split inside Store payload (with and without data descriptors, classic & ZIP64).
        for wide in (False, True):
            for descriptor in (False, True):
                store_zip = build_zip([{"name": b"stored.bin", "data": payload_b, "method": 0,
                                        "descriptor": descriptor, "signed": not wide}], wide=wide)
                split = 40960
                carve(f"store-fwd-w{int(wide)}-d{int(descriptor)}",
                      fragment_forward(store_zip, split, gap=rng.randbytes(8192)),
                      [store_zip], expect_reassembled=1)
                carve(f"store-rev-w{int(wide)}-d{int(descriptor)}",
                      fragment_reverse(store_zip, split, gap=rng.randbytes(8192)),
                      [store_zip], expect_reassembled=1)

        # 4. Streaming Python zipfile (non-seekable pipe -> Deflate + data descriptor), forward & reverse.
        class Pipe(io.BytesIO):
            def seekable(self):
                return False

            def seek(self, *args):
                raise io.UnsupportedOperation("pipe")

        pipe = Pipe()
        with zipfile.ZipFile(pipe, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("first.txt", b"hello world " * 4000)
            zf.writestr("second.bin", payload_a)
            zf.writestr("third.txt", b"footer data " * 500)
        streamed_zip = pipe.getvalue()
        carve("python-stream-deflate-fwd",
              fragment_forward(streamed_zip, 45056, gap=rng.randbytes(16384)),
              [streamed_zip], expect_reassembled=1)
        carve("python-stream-deflate-rev",
              fragment_reverse(streamed_zip, 45056, gap=rng.randbytes(16384)),
              [streamed_zip], expect_reassembled=1)

        # 5. Multi-entry archive (50 entries) split inside entry #37's Deflate payload.
        #    Interior PK\x03\x04 headers must not produce extra files.
        many_entries = []
        for i in range(50):
            data = payload_b if i == 37 else (f"entry-{i}-".encode() * 80)
            many_entries.append({"name": f"dir/item_{i:02d}.bin".encode(), "data": data, "method": 8})
        multi_zip = build_zip(many_entries, reverse_directory=True)
        entry37_pos = multi_zip.index(b"dir/item_37.bin")
        split37 = ((entry37_pos + 12000) // 512) * 512
        carve("multi-entry-50-deflate-split",
              fragment_forward(multi_zip, split37, gap=rng.randbytes(12288)),
              [multi_zip], expect_reassembled=1)

        # 6. Split inside a local file header (straddling a 512-byte boundary).
        hdr_split_zip = build_zip([
            {"name": b"a.bin", "data": b"x" * 400, "method": 0},
            {"name": b"straddling_header.txt", "data": b"payload" * 500, "method": 8, "extra_pad": b"E" * 600},
            {"name": b"c.bin", "data": b"z" * 400, "method": 0},
        ])
        hdr_pos = hdr_split_zip.index(b"straddling_header.txt")
        hdr_split = ((hdr_pos + 200) // 512) * 512
        assert hdr_pos < hdr_split < hdr_pos + 600
        carve("split-inside-local-header",
              fragment_forward(hdr_split_zip, hdr_split, gap=rng.randbytes(4096)),
              [hdr_split_zip], expect_reassembled=1)

        # 7. Split inside the Central Directory (forward & reverse).
        cd_entries = [{"name": f"cd_entry_{i:03d}.txt".encode(), "data": f"body{i}".encode() * 4, "method": 0}
                      for i in range(40)]
        cd_split_zip = build_zip(cd_entries)
        cd_start = cd_split_zip.index(b"PK\x01\x02")
        eocd_start = cd_split_zip.rindex(b"PK\x05\x06")
        cd_split = ((cd_start + (eocd_start - cd_start) // 2) // 512) * 512
        assert cd_start < cd_split < eocd_start
        carve("split-inside-cd-fwd",
              fragment_forward(cd_split_zip, cd_split, gap=rng.randbytes(4096)),
              [cd_split_zip], expect_reassembled=1)
        carve("split-inside-cd-rev",
              fragment_reverse(cd_split_zip, cd_split, gap=rng.randbytes(4096)),
              [cd_split_zip], expect_reassembled=1)

        # 8. ZIP64 split inside payload AND split between ZIP64 EOCD and EOCD.
        zip64_arc = build_zip([{"name": b"z64.bin", "data": payload_b, "method": 8}], wide=True)
        carve("zip64-deflate-split",
              fragment_forward(zip64_arc, 16384, gap=rng.randbytes(4096)),
              [zip64_arc], expect_reassembled=1)
        # Pad an entry so ZIP64 EOCD lands just before a 512-byte boundary and EOCD lands after it.
        z64_probe = build_zip([{"name": b"pad.bin", "data": b"p" * 1000, "method": 0}], wide=True)
        z64_off = z64_probe.index(b"PK\x06\x06")
        pad_needed = (512 - ((z64_off + 60) % 512)) % 512
        z64_end_split_arc = build_zip([{"name": b"pad.bin", "data": b"p" * (1000 + pad_needed), "method": 0}], wide=True)
        z64_off2 = z64_end_split_arc.index(b"PK\x06\x06")
        eocd_off2 = z64_end_split_arc.rindex(b"PK\x05\x06")
        z64_split_pt = ((z64_off2 + 56) // 512 + 1) * 512
        if z64_off2 + 56 <= z64_split_pt <= eocd_off2:
            carve("zip64-split-between-end64-and-eocd",
                  fragment_forward(z64_end_split_arc, z64_split_pt, gap=rng.randbytes(4096)),
                  [z64_end_split_arc], expect_reassembled=1)

        # 9. Multiple interleaved fragmented ZIPs + contiguous ZIP in one image.
        z1 = build_zip([{"name": b"z1.dat", "data": make_compressible(rng, 80000), "method": 8}])
        z2 = build_zip([{"name": b"z2.dat", "data": make_compressible(rng, 70000), "method": 0}])
        s1, s2 = 16384, 32768
        interleaved = (
            b"\x00" * 4096 +
            z2[s2:] +           # z2 Frag2 (reversed!)
            b"\xaa" * 2048 +
            z1[:s1] +           # z1 Frag1 (forward!)
            b"\xbb" * 2048 +
            small_zip +         # contiguous ZIP in between!
            b"\xcc" * 2048 +
            z2[:s2] +           # z2 Frag1
            b"\xdd" * 2048 +
            z1[s1:] +           # z1 Frag2
            b"\x00" * 4096
        )
        carve("interleaved-multi-zip", interleaved, [z1, z2, small_zip], expect_reassembled=2)

        # 10. Negative cases: corrupt bit, overwritten sector, 3 fragments, non-sector split -> 0 recovered.
        bad_frag2 = bytearray(deflate_single)
        bad_frag2[40000] ^= 0x01
        carve("corrupt-deflate-frag2", fragment_forward(bytes(bad_frag2), 32768), [])

        bad_store = bytearray(build_zip([{"name": b"s.bin", "data": payload_b, "method": 0}]))
        bad_store[50000] ^= 0x80
        carve("corrupt-store-frag2", fragment_forward(bytes(bad_store), 32768), [])

        # Three fragments (unsupported in P2) must never be accepted.
        three_frag = (b"\x00" * 4096 + deflate_single[:16384] + b"\xff" * 4096 +
                      deflate_single[16384:40960] + b"\xee" * 4096 + deflate_single[40960:])
        carve("three-fragments-rejected", three_frag, [])

        # Arbitrary non-sector split inside compressed data must not produce a false recovery.
        carve("unaligned-split-rejected", fragment_forward(deflate_single, 12345), [])

        # Truncated Fragment 2 must be rejected.
        carve("truncated-frag2-rejected", fragment_forward(deflate_single, 32768)[:-5000], [])

        # 11. CLI controls & caps.
        carve("no-reassembly-flag",
              fragment_forward(deflate_single, 32768, gap=b"\x00" * 1024 + small_zip + b"\x00" * 1024),
              [small_zip], options=["--no-reassembly"], expect_reassembled=0)

        carve("cap-anchors",
              fragment_forward(deflate_single, 32768),
              [], options=["--reassembly-max-anchors", "1"], code=3, stop_reason="reassembly_anchor_limit")

        carve("cap-hypotheses",
              fragment_forward(deflate_single, 32768),
              [], options=["--reassembly-max-hypotheses", "0"], code=3, stop_reason="reassembly_hypothesis_limit")

        carve("cap-reread",
              fragment_forward(deflate_single, 32768),
              [], options=["--reassembly-max-reread", "1024"], code=3, stop_reason="reassembly_reread_limit")

        for flag in ("--reassembly-max-anchors", "--reassembly-max-hypotheses",
                     "--reassembly-max-probes", "--reassembly-max-reread",
                     "--reassembly-candidate-time-ms"):
            for bad in ("-1", "10x", "18446744073709551616"):
                res = subprocess.run([program, flag, bad, str(root / "cap-reread.img")], capture_output=True)
                assert res.returncode == 2, (flag, bad, res.returncode)

        # 12. Multi-MiB Deflate split to verify inflateCopy checkpoint efficiency in practice.
        big_deflate = build_zip([{"name": b"big.bin", "data": make_compressible(rng, 6 * 1024 * 1024), "method": 8}])
        big_split = ((len(big_deflate) * 3 // 4) // 4096) * 4096
        big_records = carve("big-deflate-split",
                            fragment_forward(big_deflate, big_split, gap=rng.randbytes(65536)),
                            [big_deflate], expect_reassembled=1)
        reasm = [r for r in big_records[:-1] if r["accepted"] and r["method"] == "raw_reassembled"][0]
        ev = [e["detail"] for e in reasm["evidence"] if e["name"] == "two_fragment_reassembly"][0]
        # Verify search cost is documented in evidence and probes stay very small.
        assert "probes=" in ev and "reread_bytes=" in ev, ev
        probes = int(ev.split("probes=")[1].split(",")[0])
        assert probes <= 16, (ev, probes)

    print("All P2 two-fragment ZIP reassembly integration tests passed")


if __name__ == "__main__":
    main()
