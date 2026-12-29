#!/usr/bin/env python3
"""Opt-in P5 32GB integrated workload, SHA-256 evaluation, and cancellation benchmark.
Not part of ordinary CTest. Uses a ground-truth manifest kept strictly outside FILEEdo."""
import argparse
import collections
import hashlib
import json
import pathlib
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from generate_fixtures import make_jpeg, make_png
from p3_integration import make_docx, make_hwpx, make_plain_zip, make_pptx, make_xlsx
from p4_integration import build_exfat_volume, build_fat32_volume


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_path(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def main():
    parser = argparse.ArgumentParser(description="P5 integrated 32GB recovery workload and evaluation")
    parser.add_argument("program", help="Path to FILEEdo executable")
    parser.add_argument("--size-bytes", type=int, default=32_000_000_000,
                        help="Target disk image size in bytes (default: 32,000,000,000)")
    parser.add_argument("--dense-mib", type=int, default=64,
                        help="Total MiB of non-sparse pseudo-random background data written across image")
    parser.add_argument("--fs", choices=("fat32", "exfat"), default="exfat",
                        help="Empty quick-formatted filesystem header placed at byte 0")
    parser.add_argument("--result", type=str, default="", help="Optional JSON summary output path")
    parser.add_argument("--compare-photorec", action="store_true",
                        help="Also run photorec if installed (optional)")
    args = parser.parse_args()

    program = str(pathlib.Path(args.program).resolve())
    rng = random.Random(20261229)

    with tempfile.TemporaryDirectory(prefix="fileedo-p5-workload-") as td:
        root = pathlib.Path(td)
        img_path = root / "usb-workload.img"
        out_dir = root / "recovered"
        report_path = root / "report.jsonl"

        # 1. Generate realistic valid + negative samples (kept only in manifest, never passed to FILEEdo).
        originals = []  # list of {id, format, layout, sha256, size}
        docx_contig = make_docx(rng, body_words=12000)
        docx_fwd = make_docx(rng, body_words=18000)
        xlsx_rev = make_xlsx(rng, row_count=4500)
        pptx_fwd = make_pptx(rng, body_words=16000)
        hwpx_rev = make_hwpx(rng, body_words=16000)
        hwpx_contig = make_hwpx(rng, body_words=10000)
        zip_fwd = make_plain_zip(rng, size=240000)
        jpeg_contig = make_jpeg(65536)
        png_contig = make_png()
        pdf_contig = b"%PDF-1.7\n1 0 obj\n<< /Type /Catalog >>\nendobj\n" + (b"% payload\n" * 2048) + b"xref\n0 1\n0000000000 65535 f \ntrailer\n<< /Size 1 >>\nstartxref\n20\n%%EOF\n"

        # Negative samples that must never be falsely accepted:
        corrupt_docx = bytearray(make_docx(rng, body_words=6000))
        corrupt_docx[len(corrupt_docx) * 3 // 4] ^= 0x80
        three_frag_zip = make_plain_zip(rng, size=90000)

        # Write empty quick-formatted filesystem header at byte 0 + dense noise + spread samples.
        t_gen0 = time.monotonic()
        with img_path.open("wb") as f:
            f.truncate(args.size_bytes)
            header_vol = build_exfat_volume([], total_clusters=256, spc_shift=1) if args.fs == "exfat" \
                else build_fat32_volume([], total_clusters=256, spc=2)
            f.seek(0)
            f.write(header_vol)

            # Write dense pseudo-random blocks spread across the image to avoid zero-only scan bias.
            dense_blocks = max(1, args.dense_mib)
            block_size = 1024 * 1024
            stride = max(block_size, (args.size_bytes - 4 * block_size) // dense_blocks)
            noise_chunk = rng.randbytes(block_size)
            for b in range(dense_blocks):
                off = 2 * block_size + b * stride
                if off + block_size <= args.size_bytes:
                    f.seek(off)
                    f.write(noise_chunk)

            def plant_contiguous(label, fmt, data, offset):
                aligned = (offset // 4096) * 4096
                f.seek(aligned)
                f.write(data)
                originals.append({"id": label, "format": fmt, "layout": "contiguous",
                                  "sha256": sha256_bytes(data), "size": len(data)})

            def plant_two_frag(label, fmt, data, offset, *, reverse=False, gap_bytes=65536):
                aligned = (offset // 4096) * 4096
                split = ((len(data) // 2) // 4096) * 4096
                if split == 0:
                    split = ((len(data) // 2) // 512) * 512
                gap = rng.randbytes(gap_bytes)
                f.seek(aligned)
                if reverse:
                    f.write(data[split:])
                    f.write(b"\x00" * ((4096 - ((len(data) - split) % 4096)) % 4096))
                    f.write(gap)
                    f.write(data[:split])
                else:
                    f.write(data[:split])
                    f.write(gap)
                    f.write(data[split:])
                originals.append({"id": label, "format": fmt,
                                  "layout": "two_frag_reverse" if reverse else "two_frag_forward",
                                  "sha256": sha256_bytes(data), "size": len(data)})

            span = args.size_bytes - 16 * 1024 * 1024
            base = 4 * 1024 * 1024
            plant_contiguous("docx-contig", "docx", docx_contig, base + span * 1 // 12)
            plant_two_frag("docx-fwd", "docx", docx_fwd, base + span * 2 // 12, reverse=False)
            plant_two_frag("xlsx-rev", "xlsx", xlsx_rev, base + span * 3 // 12, reverse=True)
            plant_two_frag("pptx-fwd", "pptx", pptx_fwd, base + span * 4 // 12, reverse=False)
            plant_two_frag("hwpx-rev", "hwpx", hwpx_rev, base + span * 5 // 12, reverse=True)
            plant_contiguous("hwpx-contig", "hwpx", hwpx_contig, base + span * 6 // 12)
            plant_two_frag("zip-fwd", "zip", zip_fwd, base + span * 7 // 12, reverse=False)
            plant_contiguous("jpeg-contig", "jpeg", jpeg_contig, base + span * 8 // 12)
            plant_contiguous("png-contig", "png", png_contig, base + span * 9 // 12)
            plant_contiguous("pdf-contig", "pdf", pdf_contig, base + span * 10 // 12)

            # Plant negative samples (must produce 0 false recoveries).
            neg_off = ((base + span * 11 // 12) // 4096) * 4096
            sp_neg = ((len(corrupt_docx) // 2) // 512) * 512
            f.seek(neg_off)
            f.write(corrupt_docx[:sp_neg] + rng.randbytes(8192) + corrupt_docx[sp_neg:])
            sp3_a = ((len(three_frag_zip) // 3) // 512) * 512
            sp3_b = ((len(three_frag_zip) * 2 // 3) // 512) * 512
            f.seek(neg_off + 2 * 1024 * 1024)
            f.write(three_frag_zip[:sp3_a] + b"\xff" * 4096 + three_frag_zip[sp3_a:sp3_b] +
                    b"\xee" * 4096 + three_frag_zip[sp3_b:])
        gen_sec = time.monotonic() - t_gen0

        # 2. Run FILEEdo under /usr/bin/time to measure standalone peak RSS + wall time.
        rss_file = root / "rss.txt"
        cmd = ["/usr/bin/time", "-f", "%M", "-o", str(rss_file),
               program, "--mode", "hybrid", "--output", str(out_dir),
               "--report", str(report_path), str(img_path)]
        t0 = time.monotonic()
        proc = subprocess.run(cmd, capture_output=True, text=True)
        wall_sec = time.monotonic() - t0
        assert proc.returncode == 0, (proc.returncode, proc.stdout, proc.stderr)
        max_rss_kib = int(rss_file.read_text().strip())

        records = [json.loads(line) for line in report_path.read_text().splitlines()]
        summary = records[-1]
        accepted = [r for r in records[:-1] if r["accepted"]]

        expected_by_key = collections.Counter((o["format"], o["sha256"]) for o in originals)
        recovered_by_key = collections.Counter(
            (r["format"], sha256_path(pathlib.Path(r["output_path"]))) for r in accepted
        )
        matched = sum((expected_by_key & recovered_by_key).values())
        false_positives = sum((recovered_by_key - expected_by_key).values())
        missed = sum((expected_by_key - recovered_by_key).values())

        # 3. Measure live SIGINT cancellation latency on the same image.
        cancel_out = root / "cancel-out"
        cancel_rep = root / "cancel.jsonl"
        cproc = subprocess.Popen([program, "--mode", "hybrid", "--output", str(cancel_out),
                                  "--report", str(cancel_rep), str(img_path)],
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(0.25)
        t_sig = time.monotonic()
        cproc.send_signal(signal.SIGINT)
        cproc.communicate(timeout=10)
        cancel_latency_ms = (time.monotonic() - t_sig) * 1000.0
        cancel_recs = [json.loads(line) for line in cancel_rep.read_text().splitlines()]
        cancel_summ = cancel_recs[-1]
        tmp_leftovers = [p.name for p in cancel_out.iterdir() if p.name.endswith(".tmp")] if cancel_out.exists() else []

        report = {
            "image_bytes": args.size_bytes,
            "dense_mib": args.dense_mib,
            "quick_format_fs": args.fs,
            "fixture_generation_sec": round(gen_sec, 3),
            "wall_sec": round(wall_sec, 3),
            "cli_elapsed_ms": summary["elapsed_ms"],
            "effective_mib_per_sec": round((args.size_bytes / (1024 * 1024)) / wall_sec, 1),
            "max_rss_kib": max_rss_kib,
            "complete": summary["complete"],
            "errors": summary["errors"],
            "originals_total": len(originals),
            "matched_exact_sha256": matched,
            "missed": missed,
            "false_positives": false_positives,
            "output_bytes": summary["output_bytes"],
            "reassembly_anchors": summary["reassembly_anchors"],
            "reassembly_hypotheses": summary["reassembly_hypotheses"],
            "reassembly_probes": summary["reassembly_probes"],
            "reassembly_reread_bytes": summary["reassembly_reread_bytes"],
            "reassembly_recovered": summary["reassembly_recovered"],
            "reassembly_unresolved": summary["reassembly_unresolved"],
            "cancel_exit_code": cproc.returncode,
            "cancel_stop_reason": cancel_summ["stop_reason"],
            "cancel_latency_ms": round(cancel_latency_ms, 2),
            "cancel_tmp_leftovers": len(tmp_leftovers),
        }

        if args.compare_photorec:
            photorec = shutil.which("photorec")
            report["photorec_installed"] = bool(photorec)

        text = json.dumps(report, indent=2)
        print(text)
        if args.result:
            pathlib.Path(args.result).write_text(text + "\n")

        assert matched == len(originals) and false_positives == 0 and missed == 0, report
        assert cancel_summ["errors"] == 0 and len(tmp_leftovers) == 0, report


if __name__ == "__main__":
    main()
