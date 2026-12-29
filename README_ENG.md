[한국어](README.md) | **English**

# FILE-EdoTensei

FILE-EdoTensei is a Linux-focused C++17 forensic file-recovery tool. It combines
filesystem metadata parsing (NTFS, FAT32, and exFAT across direct, MBR, and UEFI
GPT layouts) with single-pass Aho-Corasick raw carving, bounded two-fragment raw
ZIP/ZIP64 reassembly, and strict format-specific validation. Recovered files are
written atomically as their exact original bytes alongside a streaming JSON
Lines evidence report.

It is best-effort recovery software: validation evidence and confidence scores
rank and filter candidates, rather than guaranteeing completeness or forensic
authenticity.

![C++17](https://img.shields.io/badge/C%2B%2B17-%2300599C.svg?style=for-the-badge&logo=cplusplus&logoColor=white) ![CMake](https://img.shields.io/badge/CMake-%23008FBA.svg?style=for-the-badge&logo=cmake&logoColor=white) ![Ubuntu](https://img.shields.io/badge/Ubuntu-%23E95420.svg?style=for-the-badge&logo=ubuntu&logoColor=white) ![Linux](https://img.shields.io/badge/Linux-%23FCC624.svg?style=for-the-badge&logo=linux&logoColor=black)

## Capabilities

| Area | Supported |
| --- | --- |
| **File formats** | `JPEG`, `PNG`, `PDF`, `ZIP`/`ZIP64`, `DOCX`, `XLSX`, `PPTX`, `HWPX` |
| **Partition layouts** | Direct superfloppy (offset 0), `MBR` primary partitions, `UEFI GPT` (512/4096-byte sectors, header/array CRC32, Backup GPT fallback) |
| **Filesystems** | `NTFS` (resident, nonresident, fragmented, sparse, MFT fixups), `FAT32` (active/deleted, LFN/8.3, 28-bit chains, zero-FAT fallback), `exFAT` (active/deleted, 11-sector boot checksum + Backup Boot fallback, `NoFatChain`, 32-bit chains, sparse tails) |
| **Raw fragmentation** | Two-fragment forward and reversed raw ZIP/ZIP64/Office/HWPX reassembly at 512-byte sector boundaries (including splits inside compressed streams, local headers, and central directories) |
| **Operational safety** | Read-only input, input/output/report path-conflict checks, atomic temp-file + `fsync` + rename publication, cooperative `SIGINT`/`SIGTERM` cancellation, bounded RAM and per-candidate budgets |

## Build and Test

Requires a C++17 compiler, CMake (>= 3.10), and `zlib` development headers
(`zlib1g-dev` on Debian/Ubuntu). Integration tests use Python 3 (`python3-lxml`
for XML verification; `dosfstools` and `mtools` enable real `mkfs.fat` checks).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The executable is written to `app/FILEEdo`. A sanitizer build (ASan, UBSan, and
LeakSanitizer) is also supported:

```bash
cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DFILEEDO_ENABLE_SANITIZERS=ON
cmake --build build-sanitize -j
ctest --test-dir build-sanitize --output-on-failure
```

### Opt-in Benchmarks and Large-Archive Checks

Excluded from ordinary CTest due to runtime or temporary storage requirements:

```bash
# Sparse scanner throughput baseline
python3 test/benchmark.py ./app/FILEEdo

# Real non-sparse >4 GiB ZIP64 recovery check (requires ~9 GiB free /tmp space)
python3 test/p1_large_zip.py ./app/FILEEdo --result /tmp/large-zip-result.json

# Integrated 32 GB (32,000,000,000 B) mixed recovery & SIGINT cancellation workload
python3 test/p5_workload.py ./app/FILEEdo --result /tmp/workload-32gb.json
```

## Usage

```bash
# Default hybrid recovery (direct/MBR/GPT filesystem metadata + raw carving + 2-fragment ZIP reassembly)
./app/FILEEdo disk.img

# Recover only Office/HWPX documents from a quick-formatted image with a JSONL report
./app/FILEEdo --mode hybrid --formats docx,xlsx,pptx,hwpx \
  --output recovered --report recovery.jsonl disk.img

# Metadata-only recovery from a specific filesystem
./app/FILEEdo --mode fat32 --output recovered disk.img
./app/FILEEdo --mode exfat --output recovered disk.img
./app/FILEEdo --mode ntfs  --output recovered disk.img
```

Prefer working on read-only disk images during development and analysis; use
`sudo` only when direct block-device access is required.

### CLI Options

```text
--output <directory>                Recovery destination (default: current directory)
--report <path>                     Write a streaming JSON Lines recovery report
--mode raw|ntfs|fat32|exfat|fs|hybrid Recovery source (default: hybrid)
--formats <csv>                     Comma-separated formats (jpeg,png,pdf,zip,docx,xlsx,pptx,hwpx)
--min-confidence <0-100>            Filter candidates below the confidence threshold
--time-limit <seconds>              Whole-job deadline (default: 7200; 0 disables)
--max-candidates <count>            Discovery cap (default: 100000)
--max-matches <count>               Scanner match cap (default: 1000000)
--zip-max-size <bytes>              ZIP archive cap (default: 64 GiB)
--zip-max-entries <count>           ZIP entry cap (default: 100000)
--zip-max-directory <bytes>         ZIP metadata cap (default: 64 MiB)
--zip-max-uncompressed <bytes>      ZIP expanded total cap (default: 128 GiB)
--no-reassembly                     Disable two-fragment raw ZIP reassembly
--reassembly-max-anchors <count>    Max ZIP anchors indexed (default: 200000)
--reassembly-max-hypotheses <count> Max fragment pair hypotheses (default: 10000)
--reassembly-max-probes <count>     Max split probes per candidate (default: 4096)
--reassembly-max-reread <bytes>     Max re-read bytes per candidate (default: 64 MiB)
--reassembly-candidate-time-ms <ms> Per-candidate time cap (default: 5000; 0 disables)
--reassembly-time-limit <seconds>   Reassembly phase cap (default: 0 = auto share)
```

### Modes, Budgets, Cancellation, and Exit Codes

- **`hybrid` (default)**: discovers direct volumes, MBR partitions, and UEFI
  GPT partitions, runs NTFS/FAT32/exFAT metadata recovery where detected, and
  also runs raw carving plus two-fragment ZIP reassembly. Empty or newly
  quick-formatted filesystems never exclude unallocated space, so cross-format
  recovery (`FAT32 ↔ exFAT`, `FAT32 ↔ FAT32`, `exFAT ↔ exFAT`) falls back
  seamlessly to raw carving and reassembly.
- **Explicit filesystem modes (`ntfs`, `fat32`, `exfat`, `fs`)**: inspect only
  filesystem metadata and fail with exit code `1` if no matching volume is found.
- **Phase budgeting and publication order**: already-validated contiguous and
  metadata candidates are written and synced before two-fragment reassembly
  begins. When `--time-limit` is active and `--reassembly-time-limit` is `0`,
  reassembly automatically reserves 20% of remaining time (up to 300 s) for
  final extraction and syncing.
- **Cooperative cancellation**: `SIGINT` and `SIGTERM` trigger cooperative
  shutdown (`stop_reason: "cancelled"`), remove in-flight `.tmp` files, preserve
  completed outputs, and flush the final JSONL summary.
- **Exit codes**:
  - `0`: complete run with no errors or budget cutoffs
  - `1`: runtime, path-conflict, missing-volume (explicit mode), or I/O/report error
  - `2`: invalid command-line arguments
  - `3`: incomplete run due to a deadline, resource cap, or cancellation

## Architecture

- **`VolumeScanner`**: discovers direct volumes, MBR primary partitions, and
  UEFI GPT partitions (verifying header and partition-array IEEE CRC32 with
  Backup GPT fallback).
- **Filesystem readers (`NTFSReader`, `Fat32Reader`, `ExfatReader`)**: validate
  volume geometry, arithmetic, checksums, and chains (MFT fixups, FAT32 28-bit
  loop/bounds guards, exFAT 11-sector boot checksum + Backup Boot fallback and
  entry-set checksums, `NoFatChain`, sparse tails) and produce extent-mapped
  candidates routed through `FormatRegistry`.
- **`Searcher`**: stateful Aho-Corasick scanner using a flat L1-cache-resident
  `uint16_t` transition table (packing output presence into bit 15, with a
  `uint32_t` fallback above 32,767 states), absolute 64-bit offsets across 4 MiB
  read buffers, and 4,096-byte budget check strides.
- **`CandidateReader` & `PhysicalCoverage`**: provide bounded logical reads over
  contiguous, resident, fragmented, and sparse extents without filling fragment
  gaps; overlap deduplication uses actual physical extents and favors validated
  metadata candidates on score ties.
- **`FormatRegistry` & `FormatCarver`**: shared validation and extraction
  contracts (`RecoveryCandidate`, `ValidationResult`, `RecoveryResult`). JPEG
  markers, PNG chunks/CRCs, PDF version/EOF/xref evidence, and ZIP/ZIP64
  records/streams/CRCs are implemented as independent modules.
- **`ZipReassembler`**: indexes ZIP anchors during the single raw scan, pairs
  uncovered local headers and end records into non-overlapping forward or
  reversed two-fragment hypotheses, and locates 512-byte sector split points
  using windowed Store `crc32_combine` or bounded address-stable Deflate
  `inflateCopy` checkpoints. Every candidate passes full `ZipCarver` validation
  before publication.
- **`classifyZipPackage`**: runs after full ZIP/ZIP64 validation to inspect
  bounded package descriptors (`_rels/.rels`, `[Content_Types].xml`, `mimetype`,
  `version.xml`, `META-INF/container.xml`, `.hpf`) and main-part XML roots,
  refining `docx`, `xlsx`, `pptx`, and `hwpx` across contiguous raw,
  two-fragment reassembled, and filesystem metadata paths. Conflicting,
  ambiguous, or unsupported Office subtypes stay `.zip` with warnings.
- **Atomic output**: accepted files are written to `*.tmp`, `fsync`ed, and
  atomically renamed to `recovered_<offset>.<ext>` (appending `_1`, `_2`, ...
  rather than overwriting existing files).

To add a new format, implement `FormatCarver` (patterns and logical-read
`validateContent`), set its descriptor maximum size, and register it in
`FormatRegistry`.

## Report Schema (JSON Lines)

The optional `--report <path>` writes one JSON object per candidate followed by
a final `summary` record (`report_version: 1`; additive fields preserve existing
semantics):

- **Candidate fields**: `record_type`, `report_version`, `input` (`path`, `size`),
  `offset`, `format`, `source_name`, `method` (`raw_contiguous`,
  `raw_reassembled`, `ntfs_metadata`, `fat32_metadata`, `exfat_metadata`),
  `accepted`, `output_path`, `byte_count`, `validated_length`, `skipped`,
  `stop_reason`, `confidence`, `validation` (`valid`, `truncated`, `invalid`,
  `not_validated`), `truncation_reason`, `extents`, `evidence`, `warnings`.
- **Summary fields**: `accepted`, `rejected`, `errors`, `skipped`, `discovered`,
  `matches`, `raw_scanned_bytes`, `output_bytes`, `raw_scan_performed`,
  `raw_scan_complete`, `elapsed_ms`, `reassembly_anchors`,
  `reassembly_hypotheses`, `reassembly_probes`, `reassembly_reread_bytes`,
  `reassembly_recovered`, `reassembly_unresolved`, `complete`, `stop_reason`.
- **Stop reasons**:
  - Global/discovery: `time_limit`, `cancelled`, `candidate_limit`,
    `match_limit`, `metadata_record_limit`, `io_error`
  - ZIP limits: `zip_archive_size_limit`, `zip_entry_limit`,
    `zip_directory_size_limit`, `zip_uncompressed_size_limit`
  - Reassembly limits: `reassembly_anchor_limit`, `reassembly_hypothesis_limit`,
    `reassembly_probe_limit`, `reassembly_reread_limit`,
    `reassembly_candidate_time_limit`, `reassembly_time_limit`

Confidence is normalized to `0–100` from named evidence contributions (header
validity, structural parsing, end markers, checksums/CRCs, cross-reference
evidence, and filesystem metadata consistency). Truncation and invalid structure
reduce the score. Truncated or unverified ZIP/Office/HWPX candidates are never
published as partial recoveries.

## Verification Records

Detailed validation procedures, scope limits, and measured baselines are stored
in `docs/`:

- [`docs/zip-validation.md`](docs/zip-validation.md) — contiguous ZIP/ZIP64 validation and non-sparse >4 GiB recovery (4.296 GB archive verified SHA-256 identical in 50.3 s, 21.4 MiB RSS)
- [`docs/zip-two-fragment-reassembly.md`](docs/zip-two-fragment-reassembly.md) — two-fragment raw ZIP reassembly, `inflateCopy`/`crc32_combine` search costs, and budget isolation
- [`docs/office-hwpx-classification.md`](docs/office-hwpx-classification.md) — OOXML (`docx`, `xlsx`, `pptx`) and `hwpx` classification and ambiguity handling
- [`docs/filesystem-recovery.md`](docs/filesystem-recovery.md) — direct/MBR/GPT volume discovery, NTFS/FAT32/exFAT metadata recovery, and cross-format raw fallback
- [`docs/workload-benchmark-and-hardening.md`](docs/workload-benchmark-and-hardening.md) — 512 MiB dense (1.47 s, 8.4 MiB RSS) and 32 GB integrated workload (72.2 s, 422.5 MiB/s, 8.3 MiB RSS, 1.51 ms `SIGINT` cancel latency)
- [`docs/benchmark.md`](docs/benchmark.md) — sparse scanner throughput baseline (~323–423 MiB/s Release)

## Known Limits

- Raw carving for JPEG, PNG, and PDF assumes contiguous content. Raw
  ZIP/ZIP64/Office/HWPX carving supports contiguous archives and two-fragment
  reassembly at 512-byte sector boundaries; three or more fragments and
  arbitrary byte-offset splits inside compressed data remain unsupported.
- NTFS attribute lists, compressed streams, and encrypted streams are rejected.
- ZIP supports single-volume Store and Deflate, classic and ZIP64 records, and
  data descriptors with or without signatures. Encrypted, multi-disk, SFX,
  patched, digitally signed, and other compression variants are unsupported.
  Macro-enabled or template OOXML packages (`.docm`, `.dotx`, `.xlsm`, `.pptm`)
  and ambiguous/conflicting containers retain `.zip`. No payload files are
  unpacked to disk.
- Deleted clusters may have been overwritten even when filesystem metadata
  remains.
- PDF validation checks structural evidence rather than implementing full
  ISO 32000 parsing.
- Local benchmarks use disk images on local storage rather than physical USB
  flash media; desktop GUI application open tests (Word/Excel/PowerPoint/Hangul)
  are verified separately from headless Linux CI.
- Recovery from live mounted devices can race filesystem activity; work from a
  write-protected image whenever possible.

Never commit disk images, recovered user data, or generated output.
