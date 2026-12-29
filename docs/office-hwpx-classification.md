# Office (DOCX, XLSX, PPTX) and HWPX package classification

This record documents bounded post-validation ZIP package classification
(`classifyZipPackage`) and its integration across contiguous raw carving,
two-fragment raw reassembly, and filesystem metadata recovery. Every recovered
document is still validated as a complete ZIP/ZIP64 container first and written
as its exact original compressed bytes without unpacking payloads to disk.

## Classification rules

Classification runs only after `ZipParser` verifies every local header, central
directory entry, end record, stream, and CRC. If a candidate has no package
marker entries (`[Content_Types].xml`, `_rels/.rels`, or `mimetype`), no extra
reads are performed.

### OOXML (`docx`, `xlsx`, `pptx`)

- Requires unique `[Content_Types].xml` and `_rels/.rels` entries
  (case-insensitive per ECMA-376 Open Packaging Conventions), bounded to 2 MiB
  each and parsed with a strict well-formed XML scanner that ignores comments,
  CDATA, and processing instructions.
- Locates internal `officeDocument` relationships (both Transitional
  `http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument`
  and Strict
  `http://purl.oclc.org/ooxml/officeDocument/relationships/officeDocument`) in
  `_rels/.rels`, rejecting external targets, path traversal, or multiple
  conflicting main targets.
- Verifies that the target part exists uniquely in the ZIP archive and resolves
  its content type from `[Content_Types].xml` (`Override` then `Default`):
  - `application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml`
    -> `docx` (main part XML root local name `document`)
  - `application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml`
    -> `xlsx` (main part XML root local name `workbook`)
  - `application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml`
    -> `pptx` (main part XML root local name `presentation`)
- Reads only an 8 KiB prefix of the main part to verify its XML root element.
- Conflicting main-part content types, duplicate metadata entries, malformed
  XML, or unsupported Office subtypes (e.g., macro-enabled `.docm`/`.xlsm`/`.pptm`
  or templates) fall back to `zip` with specific diagnostic warnings.

### HWPX (`hwpx`)

- Requires a unique `mimetype` entry with exact content `application/hwp+zip`,
  plus unique `version.xml` (root `HCFVersion`) and `META-INF/container.xml`
  (root `container`).
- Locates the unique `<rootfile>` with
  `media-type="application/hwpml-package+xml"`, rejecting conflicting package
  media types or ambiguous rootfiles.
- Parses the referenced `.hpf` package (`package` root), resolving manifest
  `<item>` paths in both Hancom package-root-relative (`Contents/section0.xml`)
  and OPF-relative (`section0.xml`) styles.
- Verifies that the header part exists with root `head`, every spine `<itemref>`
  resolves to an existing unique entry (allowing `header` to appear in `<spine>`
  as emitted by Hancom Hangul), and at least one non-header spine section exists
  with root `sec`.
- Other OCF containers (such as EPUB with `application/epub+zip`) remain plain
  `zip` without false HWPX warnings.

### Ambiguity and memory bounds

- A polyglot ZIP carrying both OOXML and HWPX structures is treated as ambiguous
  and kept as `zip` (`zip_classification_ambiguous`).
- Descriptor XML reads are capped at 2 MiB per metadata entry; root-element
  probes are capped at 8 KiB; `mimetype` reads are capped at 128 bytes. Oversized
  metadata falls back to `zip` (`zip_classification_metadata_too_large`).

## Pipeline integration and reporting

- `ValidationResult::detectedFormat` carries the refined subtype (`docx`,
  `xlsx`, `pptx`, `hwpx`), while `PhysicalCoverage` still deduplicates across
  the shared `"zip"` container family.
- `ZipCarver::recover` writes `recovered_<offset>.<ext>` with the classified
  extension and reports `"format": "<subtype>"` plus a
  `zip_package_classification` evidence item in JSONL schema version 1.
- Raw contiguous carving, two-fragment forward/reverse reassembly, and
  filesystem metadata recovery all invoke the same `ZipCarver::validate` path,
  so all five formats (`zip`, `docx`, `xlsx`, `pptx`, `hwpx`) share identical
  validation and classification behavior.

## Verification and application-open note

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
| Release CTest (classification suite plus existing regressions at verification time) | 10/10 passed (4.18 s) |
| ASan + UBSan + LeakSanitizer CTest | 10/10 passed (9.96 s) |
| Contiguous raw (`zip`, `docx`, `xlsx`, `pptx`, `hwpx` + JPG/PNG/PDF) | Whole-file SHA-256 identical, extensions/report exact |
| Two-fragment forward & reverse reassembly (all 5 ZIP-family formats) | Whole-file SHA-256 identical, `raw_reassembled`, 2 extents |
| NTFS metadata (resident DOCX, fragmented nonresident DOCX/XLSX/PPTX/HWPX) | Whole-file SHA-256 identical, `ntfs_metadata` |
| Independent package verification (`zipfile.testzip()` + `lxml` XML parse) | Passed on every recovered document |
| GUI application open (Microsoft Office / Hancom Hangul / LibreOffice) | Not installed in this headless Linux environment; verify separately on desktop |
