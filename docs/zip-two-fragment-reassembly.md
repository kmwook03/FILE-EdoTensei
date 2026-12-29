# Two-fragment raw ZIP reassembly

This record documents the bounded raw two-fragment ZIP/ZIP64 reassembler
(`ZipReassembler`), built on logical extent reading and full ZIP validation. It
recovers two contiguous physical fragments in logical order—both forward (with
gaps or other files between them) and reversed (second fragment physically
before the first)—without accessing filesystem metadata, original files, hashes,
or split maps.

## Anchor indexing and pairing

- During the single initial Aho-Corasick scan, `FileCarver` records ZIP anchors
  (`zip.local`, `zip.directory`, `zip.end`, `zip.zip64_end`, `zip.zip64_locator`)
  into `ZipAnchorIndex`, bounded by `--reassembly-max-anchors`.
- Contiguous and metadata candidates are validated first. Anchors inside already
  validated ZIP extents are skipped so interior local headers of contiguous
  archives do not create redundant reassembly work.
- For each uncovered EOCD anchor (`offsetE`) with logical offset `E` and total
  length `L`, any byte at logical offset `y >= k` in fragment 2 lies at physical
  offset `offsetE - (E - y)`. A pair `(offset1, offsetE)` can form
  non-overlapping fragments if and only if `offsetE > offset1 + E` (forward) or
  `offsetE + (L - E) <= offset1` (reverse).
- When the Central Directory is intact in fragment 2 (`k <= D`), uncovered local
  headers are indexed by `(method, flags, timestamp, nameLen)` to pair `offset1`
  with Entry 0 in O(1), then binary search over Central Directory entry offsets
  narrows the split point `k` to a single straddling entry (or local header).
- When the split lies inside the Central Directory or ZIP64 end records
  (`D < k <= E`), `offset1` is derived from `zip.directory` / `zip.zip64_end`
  anchors and verified across the split directory before full archive validation.

## Split-point search and state reuse

- **Store (`method == 0`)**: computes prefix CRC32 values along fragment 1 in
  bounded windows (<= 1 MiB of uint32 CRC checkpoints per window) and combines
  running reverse suffix CRC32 values along fragment 2 with zlib `crc32_combine`,
  reading each fragment linearly rather than re-hashing from offset 0 per split.
- **Deflate (`method == 8`)**: scans fragment 1 forward once with `inflate` to
  locate `k_fail` while keeping at most `maximumCheckpoints` (default 32)
  address-stable `inflateCopy` checkpoints (doubling stride + a rolling 64 KiB
  recent checkpoint). It then searches backwards from `k_fail` in 16-sector
  windows, cloning the prefix state with `inflateCopy` and reading an initial
  4 KiB fast-reject slice from fragment 2 before expanding the remainder.
- **Full verification**: every candidate split must pass full `ZipCarver`
  validation across all entries, CRCs, lengths, descriptors, central directory,
  and end records before publication. Partial or unverified ZIPs are never
  written to disk.

## Resource limits and unresolved reporting

| CLI option | Default | Scope / Stop reason |
| --- | --- | --- |
| `--no-reassembly` | enabled | Disables two-fragment raw reassembly |
| `--reassembly-max-anchors` | 200,000 | Anchor index cap (`reassembly_anchor_limit`) |
| `--reassembly-max-hypotheses` | 10,000 | Total `(offset1, offsetE)` pair cap (`reassembly_hypothesis_limit`) |
| `--reassembly-max-probes` | 4,096 | Per-candidate split probes (`reassembly_probe_limit`) |
| `--reassembly-max-reread` | 67,108,864 bytes | Per-candidate re-read bytes (`reassembly_reread_limit`) |
| `--reassembly-candidate-time-ms` | 5,000 ms | Per-candidate time cap (`reassembly_candidate_time_limit`) |

Per-candidate limits isolate difficult or corrupt candidates: when one candidate
hits a probe, re-read, or time cap, it is emitted to the JSONL report with
`method: "raw_reassembled"`, `validation: "not_validated"`, `skipped: true`, and
the exact `stop_reason`, while remaining candidates still run. Any hit limit
marks the summary `complete: false` and returns exit code 3.

## Supported scope and known limits

- Targets two fragments split at 512-byte sector boundaries (including 4 KiB+
  cluster boundaries) as well as anchor-exact entry/directory boundaries.
- Supports Store and Deflate, classic and ZIP64, data descriptors (signed and
  unsigned), multi-entry archives, splits inside compressed payloads, splits
  inside local headers/extra fields, and splits inside the Central Directory or
  between ZIP64 EOCD and EOCD.
- Out of scope: three or more fragments, arbitrary non-sector-aligned
  splits inside compressed data, and splits inside the 4-byte `PK\x05\x06` EOCD
  signature or trailing archive comment. Office/HWPX subtype classification is
  documented in [`office-hwpx-classification.md`](office-hwpx-classification.md).
- In long dynamic Huffman Deflate blocks with a full 32 KiB sliding window,
  garbage bytes past `k_true` can decode as valid symbols for several KiB before
  triggering `Z_DATA_ERROR` or `Z_STREAM_END`; backwards search still handles
  this via `inflateCopy` checkpoints, bounded by the per-candidate caps above.

## Repeatable verification and local measurements

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure

cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DFILEEDO_ENABLE_SANITIZERS=ON
cmake --build build-sanitize -j 4
ctest --test-dir build-sanitize --output-on-failure
```

Environment: Linux x86-64, GCC 13.3.0, zlib 1.3, Release build.

| Check / Workload | Result |
| --- | --- |
| Release CTest (core, ZIP, reassembly, and legacy suites at verification time) | 8/8 passed (4.28 s) |
| ASan + UBSan + LeakSanitizer CTest | 8/8 passed (9.40 s) |
| 16 MiB Deflate (14.1 MiB packed, split at 75%) forward | 417 ms, 7 probes, 31.9 MiB read, max RSS 7,068 KiB, SHA-256 identical |
| 16 MiB Deflate (14.1 MiB packed, split at 75%) reverse | 490 ms, 10 probes, 42.4 MiB read, SHA-256 identical |
| 16 MiB Store (16.8 MiB, split at 75%) forward | 144 ms, 2 probes, 21.0 MiB read, max RSS 5,496 KiB, SHA-256 identical |
| 16 MiB Store (16.8 MiB, split at 75%) reverse | 129 ms, 2 probes, 16.8 MiB read, SHA-256 identical |
| 16 MiB Deflate with corrupt fragment 2 | 417 ms, 870 probes, stopped at `reassembly_reread_limit` (exit 3, 0 accepted) |

These measurements validate two-fragment reassembly on local disk images; for
32 GB integrated workload benchmarks, see
[`workload-benchmark-and-hardening.md`](workload-benchmark-and-hardening.md).
