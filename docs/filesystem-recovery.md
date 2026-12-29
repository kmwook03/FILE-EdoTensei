# Volume discovery (MBR/GPT) and FAT32/exFAT recovery

This record documents common volume discovery (`VolumeScanner`) across direct
superfloppy volumes, MBR primary partitions, and UEFI GPT partitions, native
`Fat32Reader` and `ExfatReader` metadata recovery, and integration of
`NTFSReader` with the same volume slices.

## Volume discovery (`VolumeScanner`)

- **Direct volume (offset 0)**: detects NTFS (`NTFS    `), exFAT (`EXFAT   `),
  and FAT32 BPBs directly at byte 0. When neither GPT nor MBR is present, a
  direct slice at offset 0 is still probed so backup boot sectors (such as the
  exFAT Backup Boot Region at sectors 12..23) can be recovered.
- **GPT (UEFI)**: validates `EFI PART`, header size, header IEEE CRC32, `MyLBA`,
  usable LBA range, partition array bounds, and partition entry array IEEE
  CRC32 for both 512-byte and 4096-byte (4Kn) sectors. If the primary GPT header
  at LBA 1 is damaged, falls back to the Backup GPT header at the last sector.
- **MBR**: validates `0x55AA` and primary partition entries (skipping empty,
  protective `0xEE`, extended, and out-of-bounds entries).

## FAT32 metadata recovery (`Fat32Reader`)

- Validates BPB sector/cluster geometry, FAT table size against cluster count,
  root cluster bounds, and 64-bit byte-offset arithmetic without overflow.
- Traverses root and nested subdirectories with visited-cluster cycle guards,
  depth limit (64), entry scan cap, and shared `WorkBudget`. Decodes 8.3 short
  names and Long File Name (LFN) entries with short-name checksum verification.
- Follows 28-bit FAT32 cluster chains while rejecting cycles/loops, bad
  clusters (`0x0FFFFFF7`), out-of-range clusters, and chains ending before the
  declared file size. Coalesces contiguous clusters into compact physical
  extents.
- Handles deleted (`0xE5`) entries: uses the FAT chain when still intact, or
  falls back to a bounded contiguous extent from `firstCluster` when deletion
  zeroed the FAT entry. Every candidate must still be identified by
  `FormatRegistry` and validated by its format module before publication.

## exFAT metadata recovery (`ExfatReader`)

- Validates the 12-sector Main Boot Region (signature, `MustBeZero`, shifts,
  FAT/Cluster Heap geometry, and Microsoft exFAT 11-sector boot checksum in
  sector 11), falling back to the Backup Boot Region (sectors 12..23) when the
  primary boot region is damaged.
- Parses active (`0x85`/`0xC0`/`0xC1`) and deleted (`0x05`/`0x40`/`0x41`)
  directory entry sets, verifying `SetChecksum` (restoring cleared `InUse` bits
  for deleted sets as written by OS deletions) and `ValidDataLength <= DataLength`.
- Supports both `NoFatChain == 1` contiguous allocation (without consulting the
  FAT table) and `NoFatChain == 0` 32-bit FAT cluster chains with cycle, bad
  cluster (`0xFFFFFFF7`), out-of-range, and early-EOC validation, plus sparse
  tails when `ValidDataLength < DataLength` and contiguous fallback for deleted
  zeroed-FAT entries.

## Cross-format and CLI behavior

- Preserves `--mode raw|ntfs|hybrid` and adds `--mode fat32`, `--mode exfat`,
  and `--mode fs` (any supported filesystem metadata only).
- Explicit filesystem modes fail with exit code 1 when no matching volume is
  found.
- In `hybrid` mode, empty or newly quick-formatted FAT32/exFAT volumes (such as
  FAT32↔exFAT, FAT32↔FAT32, or exFAT↔exFAT) never exclude unallocated space:
  raw scanning and two-fragment reassembly run normally to recover surviving
  contiguous and two-fragment files.
- Validated metadata candidates (`ntfs_metadata`, `fat32_metadata`,
  `exfat_metadata`) win overlap ties against raw duplicates while sharing
  `PhysicalCoverage` and Office/HWPX classification.

## Verification

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure

cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DFILEEDO_ENABLE_SANITIZERS=ON
cmake --build build-sanitize -j 4
ctest --test-dir build-sanitize --output-on-failure
```

| Check | Result |
| --- | --- |
| Release CTest (filesystem suite plus existing regressions at verification time) | 12/12 passed (5.13 s) |
| ASan + UBSan + LeakSanitizer CTest | 12/12 passed (11.71 s) |
| FAT32 direct / MBR / GPT / hybrid + real `mkfs.fat -F 32` + `mcopy` | Whole-file SHA-256 identical (`fat32_metadata`) |
| exFAT direct / MBR / GPT / hybrid / Backup Boot + `NoFatChain` + FAT chain + deleted | Whole-file SHA-256 identical (`exfat_metadata`) |
| NTFS inside GPT partition | Whole-file SHA-256 identical (`ntfs_metadata`) |
| Cross-format & quick-reformat (`FAT32↔exFAT`, `FAT32↔FAT32`, `exFAT↔exFAT`) | Surviving contiguous & 2-fragment DOCX/XLSX/PPTX/HWPX recovered with exact SHA-256 |
