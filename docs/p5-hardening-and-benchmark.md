# P5: 32 GB integrated workload, budget allocation, and hardening

P5 completes the renewal roadmap with scanner throughput optimization,
signal-based cooperative cancellation, phase-aware budget allocation, format
filtering, path-conflict hardening, additive JSONL resource reporting, and
reproducible 32 GB (`32,000,000,000`-byte) workload verification.

## Performance and operational hardening

- **Flat L1-resident Aho-Corasick scanner (`Searcher`)**: replaces the per-node
  1,056-byte struct array with a contiguous `uint16_t` transition table (packing
  the output-presence bit into bit 15, falling back to `uint32_t` if state count
  exceeds 32,767), hoists budget checks to 4,096-byte strides, and increases the
  raw scan buffer to 4 MiB. Release throughput increased from ~260–293 MiB/s to
  ~323–423 MiB/s on the local host.
- **Cooperative `SIGINT`/`SIGTERM` cancellation**: installs async-signal-safe
  `sigaction` handlers (without `SA_RESTART`) linked to `WorkBudget` via a
  `volatile sig_atomic_t` flag. Cancellation stops scanning/validation/extraction
  cooperatively, deletes any in-flight `.tmp` files, keeps already-published
  files intact, writes the final JSONL summary with `stop_reason: "cancelled"`,
  and exits with code 3.
- **Contiguous/metadata-first publication and phase budget**: already-validated
  contiguous and metadata candidates are written and synced before
  `ZipReassembler` runs. When a global `--time-limit` is set and
  `--reassembly-time-limit` is unset (`0`), reassembly automatically reserves
  20% of remaining time (capped at 300 s) for final extraction and syncing.
- **Format filtering (`--formats`)**: restricts discovery, validation,
  reassembly, and publication to a comma-separated list of formats
  (`jpeg`/`jpg`, `png`, `pdf`, `zip`, `docx`, `xlsx`, `pptx`, `hwpx`). When no
  ZIP-family format is selected, ZIP anchor indexing and reassembly are skipped.
- **Path-conflict checks**: `FileCarver::initialize` rejects directory inputs,
  output paths equal to the input or pointing to existing regular files, and
  report paths equal to the input or pointing to existing directories.
- **Additive JSONL summary metrics** (`report_version: 1`): adds
  `output_bytes`, `reassembly_anchors`, `reassembly_hypotheses`,
  `reassembly_probes`, `reassembly_reread_bytes`, `reassembly_recovered`, and
  `reassembly_unresolved` to the summary record without changing existing fields.

## Reproducible measurements

Environment: Linux x86-64 / WSL2, Intel Core i5-1135G7 (8 logical CPUs),
GCC 13.3.0, zlib 1.3, Release build, local NVMe/WSL filesystem (not a physical
USB flash drive; physical USB read speed depends on host controller and media).

### Verification suites

| Check | Result |
| --- | --- |
| Release CTest (`unit`, `p0`–`p5` unit & integration, `integration`) | 14/14 passed (5.79 s) |
| ASan + UBSan + LeakSanitizer CTest | 14/14 passed (11.56 s) |

### Integrated workloads (`test/p5_workload.py`)

Both runs evaluate 10 valid originals (`docx`, `xlsx`, `pptx`, `hwpx`, `zip`,
`jpeg`, `png`, `pdf` — 5 contiguous + 5 forward/reverse two-fragment) plus 2
negative samples (corrupt 2-fragment DOCX, 3-fragment ZIP) under a newly
quick-formatted empty filesystem header, comparing whole-file SHA-256 against an
external manifest never passed to `FILEEdo`.

```bash
python3 test/p5_workload.py ./app/FILEEdo --size-bytes 536870912 --dense-mib 500 --fs fat32
python3 test/p5_workload.py ./app/FILEEdo --size-bytes 32000000000 --dense-mib 256 --fs exfat
```

| Metric | 512 MiB dense (500 MiB random, FAT32 header) | 32 GB (`32,000,000,000` B, 256 MiB random, exFAT header) |
| --- | ---: | ---: |
| Wall time / CLI elapsed | 1.473 s / 1,467 ms | 72.225 s / 72,219 ms |
| Effective throughput | 347.5 MiB/s | 422.5 MiB/s |
| Peak standalone RSS (`/usr/bin/time`) | 8,412 KiB | 8,324 KiB |
| Exact SHA-256 matched / originals | 10 / 10 (100%) | 10 / 10 (100%) |
| Missed / false positives | 0 / 0 | 0 / 0 |
| Reassembly hypotheses / probes / re-read | 7 / 166 / 2.22 MiB | 7 / 196 / 2.31 MiB |
| Live `SIGINT` cancellation latency | 0.87 ms (exit 3, 0 `.tmp`) | 1.51 ms (exit 3, 0 `.tmp`) |

Notes:
- Peak memory stays flat (~8.1–8.2 MiB) between 512 MiB and 32 GB, confirming
  recovery memory does not scale with disk image size.
- `photorec` was not installed in this environment (`photorec_installed: false`);
  the script exposes `--compare-photorec` for hosts where PhotoRec is available.
- Physical USB 2.0/3.0 throughput, Windows quick-format traces, and desktop GUI
  application open tests (Word/Excel/PowerPoint/Hangul) remain external
  environment checks distinct from these local-filesystem benchmarks.
