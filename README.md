# 💾 FILE-EdoTensei
FILE-EdoTensei is a Linux-focused C++17 forensic file-recovery tool. It scans an
image once with Aho-Corasick, validates each discovered candidate with a
format-specific parser, and writes deterministic evidence and recovery results.
It is best-effort software: a high score is useful ranking evidence, not a claim
that recovered content is complete or authentic.

## Skills & Environment

![C++](https://img.shields.io/badge/c%2B%2B-%2300599C.svg?style=for-the-badge&logo=cplusplus&logoColor=white) ![CMake](https://img.shields.io/badge/CMake-%23008FBA.svg?style=for-the-badge&logo=cmake&logoColor=white) ![Ubuntu](https://img.shields.io/badge/Ubuntu-%23E95420.svg?style=for-the-badge&logo=ubuntu&logoColor=white) ![Linux](https://img.shields.io/badge/Linux-%23FCC624.svg?style=for-the-badge&logo=linux&logoColor=black)

## Build and test
Requires a C++17 compiler, CMake, and the zlib development package (`zlib1g-dev`
on Debian/Ubuntu). Python 3 is used by integration tests.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The executable is written to `app/FILEEdo`. A sanitizer configuration is also
available:

```bash
cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DFILEEDO_ENABLE_SANITIZERS=ON
cmake --build build-sanitize
ctest --test-dir build-sanitize --output-on-failure
```

Tests use dependency-free C++ checks and deterministic fixtures produced by
`test/generate_fixtures.py`. The fixtures cover mixed content, corrupt and
truncated files, repeat runs, and a signature crossing the 1 MiB scan boundary.
Core reader and budget tests also compare recovered SHA-256 hashes, exercise
reversed and sparse NTFS extents and fragmented MFT records, and check deadlines
with an injected clock. The reader tests cover physical offsets above 4 GiB
using a sparse temporary file. ZIP/ZIP64 tests cover CRC and stream verification,
descriptor variants, resource limits, and ZIP recovery through NTFS extent
mappings, while two-fragment reassembly, Office/HWPX classification, FAT32/exFAT/GPT
recovery, and format filtering each have dedicated unit and integration suites.
An opt-in large-archive test writes and recovers an actual, non-sparse archive
larger than 4 GiB (allow at least 9 GiB of free temporary space):

```bash
python3 test/p1_large_zip.py ./app/FILEEdo --result /tmp/large-zip-result.json
```

Detailed verification records and measurements are in `docs/`:

- [`docs/zip-validation.md`](docs/zip-validation.md): contiguous ZIP/ZIP64 validation and large-archive measurements
- [`docs/zip-two-fragment-reassembly.md`](docs/zip-two-fragment-reassembly.md): two-fragment raw ZIP reassembly, search cost, and unresolved limits
- [`docs/office-hwpx-classification.md`](docs/office-hwpx-classification.md): Office (`docx`, `xlsx`, `pptx`) and `hwpx` package classification
- [`docs/filesystem-recovery.md`](docs/filesystem-recovery.md): direct/MBR/GPT volume discovery and FAT32/exFAT recovery
- [`docs/workload-benchmark-and-hardening.md`](docs/workload-benchmark-and-hardening.md): 32 GB integrated workload, budget allocation, and cancellation latency
- [`docs/benchmark.md`](docs/benchmark.md): sparse scanner throughput baseline

For repeatable throughput measurements, generate sparse images with
`python3 test/benchmark.py ./app/FILEEdo` or run the opt-in 32 GB mixed
recovery workload with `python3 test/p5_workload.py ./app/FILEEdo`.

## Usage
```bash
./app/FILEEdo disk.img
```

Available options are:

```text
--output <directory>       Recovery destination (default: current directory)
--report <path>            Streaming JSON Lines report
--mode raw|ntfs|fat32|exfat|fs|hybrid Recovery source (default: hybrid)
--formats <csv>            Comma-separated formats (jpeg,png,pdf,zip,docx,xlsx,pptx,hwpx)
--min-confidence <0-100>   Reject candidates below the threshold
--time-limit <seconds>    Whole-job deadline (default: 7200; 0 disables)
--max-candidates <count>  Discovery cap (default: 100000)
--max-matches <count>     Scanner match cap (default: 1000000)
--zip-max-size <bytes>    ZIP archive cap (default: 64 GiB)
--zip-max-entries <count> ZIP entry cap (default: 100000)
--zip-max-directory <bytes> ZIP metadata cap (default: 64 MiB)
--zip-max-uncompressed <bytes> ZIP expanded total cap (default: 128 GiB)
--no-reassembly           Disable two-fragment raw ZIP reassembly
--reassembly-max-anchors <count> Max ZIP anchors indexed (default: 200000)
--reassembly-max-hypotheses <count> Max fragment pair hypotheses (default: 10000)
--reassembly-max-probes <count> Max split probes per candidate (default: 4096)
--reassembly-max-reread <bytes> Max re-read bytes per candidate (default: 64 MiB)
--reassembly-candidate-time-ms <ms> Per-candidate time cap (default: 5000; 0 disables)
--reassembly-time-limit <seconds> Reassembly phase cap (default: 0 = auto share)
```

`hybrid` discovers direct volumes, MBR partitions, and UEFI GPT partitions,
runs NTFS, FAT32, and exFAT metadata recovery where detected, and also runs raw
carving plus two-fragment ZIP reassembly. If no filesystem is detected (or a
quick-formatted filesystem has an empty directory) it falls back seamlessly to
raw recovery without excluding unallocated space. Explicit `ntfs`, `fat32`,
`exfat`, and `fs` modes fail on unsupported input. Prefer image files during
development; only use `sudo` when direct access to a block device is necessary.

Candidate and match caps stop discovery while retained candidates can still be
validated and saved. The match cap counts all scanner patterns, including footers.
A zero count permits no candidates or matches. The deadline covers discovery,
validation, and extraction. Completed files remain available; interrupted temporary
outputs are removed. Checks are cooperative: blocking I/O, syncing, and final
reporting can delay termination. `SIGINT`/`SIGTERM` triggers cooperative cancellation (`stop_reason: "cancelled"`,
exit 3), removes in-flight temporary outputs, keeps already-published files, and
flushes the JSONL summary. Already-validated contiguous and metadata files are
published before two-fragment reassembly runs. Exit codes are 0 for a complete
run, 1 for runtime errors, 2 for invalid arguments, and 3 for a budget-limited
or cancelled incomplete run.
The two-hour limit is an execution budget, not a measured physical-USB guarantee.

## Architecture

- `Searcher` is a stateful Aho-Corasick scanner. Pattern IDs are stable, matches
  use absolute 64-bit offsets, and automaton state crosses read boundaries.
- `FormatRegistry` owns descriptors and `FormatCarver` implementations.
  `RecoveryCandidate`, `ValidationResult`, and `RecoveryResult` are the shared
  contracts between discovery, validation, extraction, NTFS, and reporting.
- `CandidateReader` exposes bounded logical reads over raw, resident, fragmented,
  and sparse content. `validatedLength` counts logical bytes, independently of
  physical placement. Overlap selection uses the actual physical extents and
  favors metadata candidates when scores tie.
- `WorkBudget` shares a monotonic deadline and discovery limits across scanning,
  NTFS reads, format validation, reassembly, and extraction. Its clock can be supplied by tests.
- `ZipReassembler` indexes ZIP anchors during the single raw scan and pairs
  uncovered local headers and end records into two-fragment hypotheses (forward
  or reversed, split at 512-byte sector boundaries). Store splits use windowed
  prefix CRC32 + `crc32_combine`; Deflate splits use bounded `inflateCopy`
  checkpoints with backwards search from stream failure. Every candidate still
  passes full `ZipCarver` validation before publication.
- After full ZIP/ZIP64 container validation, `classifyZipPackage` inspects
  bounded package descriptors (`_rels/.rels`, `[Content_Types].xml`, `mimetype`,
  `version.xml`, `META-INF/container.xml`, `.hpf`) and main-part XML roots to
  classify `docx`, `xlsx`, `pptx`, and `hwpx` across raw contiguous, two-fragment
  reassembled, and NTFS metadata paths. Ambiguous, conflicting, or unsupported
  Office subtypes remain `.zip` with diagnostic warnings.
- Candidates are validated through random-access reads before any output is
  created. JPEG markers, PNG chunks and CRCs, and PDF version/EOF/xref evidence
  are handled by separate modules.
- Accepted content is written completely to a temporary file, synced, and
  atomically renamed. Existing output is never overwritten; `_1`, `_2`, and so
  on are selected deterministically.
- `VolumeScanner` discovers direct volumes, MBR primary partitions, and UEFI GPT
  partitions (verifying header/array CRC32 with Backup GPT fallback).
- NTFS, FAT32, and exFAT readers validate volume geometry and arithmetic,
  guard against loops/overflows/corrupt checksums (including MFT fixups, exFAT
  11-sector boot checksums with backup boot fallback, and exFAT entry-set
  checksums), and support active/deleted records, fragmented cluster chains,
  exFAT `NoFatChain`, and sparse tails. Metadata-derived extent streams are
  validated by the same format modules (including Office/HWPX classification)
  as raw candidates.

The extension point for a new format is `FormatCarver`: add stable header and
structural patterns, implement `validateContent` using logical reads, then register the
module in `FormatRegistry`. Maximum recovery size is held by each format's
descriptor.

## Report schema
The optional report is JSON Lines so records remain useful if a later candidate
fails. Each candidate record contains:

- `record_type`, `report_version`, and input path/size;
- absolute start offset and physical/sparse extents;
- format, recovery method, output path, and recovered byte count;
- accepted state, validation state, confidence, and truncation reason;
- logical `validated_length`, `skipped`, and `stop_reason`;
- named score contributions and warnings.

The final line is a summary with accepted, rejected, and error counts. Version 1
fields keep their meaning; incompatible schema changes require a new
`report_version`.
Additional summary fields include `complete`, `stop_reason`, `skipped`, `discovered`,
`matches`, `raw_scan_performed`, `raw_scan_complete`, `raw_scanned_bytes`,
`output_bytes`, `reassembly_anchors`, `reassembly_hypotheses`,
`reassembly_probes`, `reassembly_reread_bytes`, `reassembly_recovered`,
`reassembly_unresolved`, and `elapsed_ms`. `rejected` includes retained candidates that were not saved;
`skipped` identifies those left unfinished. Candidates omitted by a discovery cap
cannot be counted as known rejects. `discovered` counts retained discoveries before
deduplication. A deadline or cancellation is not reported as source corruption;
unfinished validation uses `not_validated`. Actual read failures use `io_error`.
An empty stop reason indicates no recorded stop condition.
ZIP resource limits use `zip_archive_size_limit`, `zip_entry_limit`,
`zip_directory_size_limit`, or `zip_uncompressed_size_limit`. Two-fragment reassembly limits use `reassembly_anchor_limit`,
`reassembly_hypothesis_limit`, `reassembly_probe_limit`,
`reassembly_reread_limit`, `reassembly_candidate_time_limit`, or
`reassembly_time_limit`. The candidate is
skipped and the job is incomplete (exit 3); other candidates can still finish.
Unsupported ZIP features and invalid ZIP structures are rejected with specific
warnings. Truncated ZIP candidates are never published as partial recoveries.

## Validation and confidence
Confidence is normalized to 0–100 from named contributions: header evidence,
structural parsing, valid end markers, PNG checksums or PDF cross-reference
evidence, and NTFS extent consistency. Truncation and invalid structure reduce
the score. The threshold filters output but rejected candidates are still
reported.

## Known limits

- Raw carving for JPEG, PNG, and PDF assumes contiguous content. Raw ZIP/ZIP64
  carving also supports two-fragment reassembly at 512-byte sector boundaries
  (forward or reversed); three or more fragments and arbitrary byte-offset
  splits inside compressed data remain unsupported.
- NTFS attribute lists, compressed streams, and encrypted streams are rejected.
- ZIP supports single-volume Store and Deflate, classic and ZIP64 records, and
  data descriptors with or without signatures. Every entry's size and CRC must
  pass before the original compressed bytes are copied. Encrypted, multi-disk,
  SFX, patched, digitally signed, and other compression variants are unsupported.
  Verified ZIP containers are classified as `docx`, `xlsx`, `pptx`, or `hwpx`
  only when package relationships, content types/manifests, and main-part XML
  roots agree; macro-enabled/template/ambiguous packages retain `.zip`. No
  payload files are unpacked to disk.
- Deleted clusters may have been overwritten even when metadata remains.
- PDF validation is structural evidence, not a full implementation of ISO 32000.
- Recovery from live devices can race filesystem activity. Work from a
  write-protected image whenever possible.

Never commit disk images, recovered user data, or generated output.
