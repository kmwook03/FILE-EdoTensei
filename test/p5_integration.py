#!/usr/bin/env python3
"""Integration tests for P5: --formats filtering, path conflict guards,
summary resource metrics, and live SIGINT cooperative cancellation."""
import collections
import hashlib
import json
import pathlib
import random
import signal
import subprocess
import sys
import tempfile
import time

from generate_fixtures import make_jpeg, make_png
from p3_integration import make_docx, make_hwpx, make_plain_zip, make_xlsx


def sha256_path(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def main():
    program = str(pathlib.Path(sys.argv[1]).resolve())
    rng = random.Random(20260505)

    with tempfile.TemporaryDirectory(prefix="fileedo-p5-") as temporary:
        root = pathlib.Path(temporary)
        docx = make_docx(rng, body_words=1000)
        xlsx = make_xlsx(rng, row_count=200)
        hwpx = make_hwpx(rng, body_words=1000)
        plain_zip = make_plain_zip(rng, size=8000)
        jpeg = make_jpeg(512)
        png = make_png()

        # Mixed image: contiguous zip, xlsx, jpeg, png + two-fragment docx & contiguous hwpx
        split = ((len(docx) // 2) // 512) * 512
        mixed = (
            b"\x00" * 4096 + plain_zip + b"\x00" * 4096 +
            xlsx + b"\x00" * 4096 +
            jpeg + b"\x00" * 4096 +
            png + b"\x00" * 4096 +
            hwpx + b"\x00" * 4096 +
            docx[:split] + rng.randbytes(4096) + docx[split:] + b"\x00" * 4096
        )
        mixed_path = root / "mixed.img"
        mixed_path.write_bytes(mixed)

        # 1. --formats docx,hwpx recovers ONLY docx (via reassembly) and hwpx (contiguous).
        out1 = root / "out-docs"
        rep1 = root / "rep-docs.jsonl"
        p1 = subprocess.run([program, "--mode", "raw", "--formats", "docx,hwpx",
                             "--output", str(out1), "--report", str(rep1), str(mixed_path)],
                            capture_output=True, text=True)
        assert p1.returncode == 0, (p1.returncode, p1.stdout, p1.stderr)
        recs1 = [json.loads(line) for line in rep1.read_text().splitlines()]
        summ1 = recs1[-1]
        acc1 = [r for r in recs1[:-1] if r["accepted"]]
        assert summ1["complete"] and summ1["errors"] == 0 and summ1["accepted"] == 2
        assert summ1["output_bytes"] == len(docx) + len(hwpx)
        assert summ1["reassembly_recovered"] == 1 and summ1["reassembly_anchors"] > 0
        got1 = collections.Counter((r["format"], sha256_path(pathlib.Path(r["output_path"]))) for r in acc1)
        want1 = collections.Counter([("docx", hashlib.sha256(docx).hexdigest()),
                                     ("hwpx", hashlib.sha256(hwpx).hexdigest())])
        assert got1 == want1, (got1, want1)

        # 2. --formats jpg,png recovers ONLY jpeg and png and skips ZIP anchor indexing.
        out2 = root / "out-img"
        rep2 = root / "rep-img.jsonl"
        p2 = subprocess.run([program, "--mode", "raw", "--formats", "jpg,png",
                             "--output", str(out2), "--report", str(rep2), str(mixed_path)],
                            capture_output=True, text=True)
        assert p2.returncode == 0, (p2.returncode, p2.stdout, p2.stderr)
        recs2 = [json.loads(line) for line in rep2.read_text().splitlines()]
        summ2 = recs2[-1]
        assert summ2["accepted"] == 2 and summ2["reassembly_anchors"] == 0
        assert summ2["output_bytes"] == len(jpeg) + len(png)

        # 3. Invalid --formats and --reassembly-time-limit values return exit 2.
        for args in (["--formats", ""], ["--formats", "unknown"], ["--formats", "docx,"],
                     ["--reassembly-time-limit", "-1"], ["--reassembly-time-limit", "abc"]):
            res = subprocess.run([program, *args, str(mixed_path)], capture_output=True)
            assert res.returncode == 2, (args, res.returncode)

        # 4. Path conflicts return exit 1 and never modify input.
        before = sha256_path(mixed_path)
        existing_dir = root / "some-dir"
        existing_dir.mkdir()
        for args in (["--output", str(mixed_path), str(mixed_path)],
                     ["--report", str(existing_dir), str(mixed_path)],
                     [str(existing_dir)]):
            res = subprocess.run([program, *args], capture_output=True)
            assert res.returncode == 1, (args, res.returncode)
        assert sha256_path(mixed_path) == before

        # 5. Live SIGINT cooperative cancellation on a 1 GiB sparse image.
        big_img = root / "cancel-1g.img"
        with big_img.open("wb") as f:
            f.truncate(1024 * 1024 * 1024)
        out_c = root / "out-cancel"
        rep_c = root / "rep-cancel.jsonl"
        proc = subprocess.Popen([program, "--mode", "raw", "--output", str(out_c),
                                 "--report", str(rep_c), str(big_img)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(0.08)
        t_sig = time.monotonic()
        proc.send_signal(signal.SIGINT)
        stdout, stderr = proc.communicate(timeout=5)
        latency_ms = (time.monotonic() - t_sig) * 1000.0
        # If the machine was ultra-fast and finished 1 GiB in <80ms, accept 0; otherwise assert clean exit 3.
        assert proc.returncode in (0, 3), (proc.returncode, stdout, stderr)
        recs_c = [json.loads(line) for line in rep_c.read_text().splitlines()]
        summ_c = recs_c[-1]
        assert summ_c["record_type"] == "summary" and summ_c["errors"] == 0
        if proc.returncode == 3:
            assert not summ_c["complete"] and summ_c["stop_reason"] == "cancelled", summ_c
            assert latency_ms < 1000.0, f"cancellation latency too high: {latency_ms:.1f} ms"
        if out_c.exists():
            assert all(not p.name.endswith(".tmp") for p in out_c.iterdir())

    print("All P5 integration tests passed")


if __name__ == "__main__":
    main()
