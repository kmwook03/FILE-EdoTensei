**한국어** | [English](README_ENG.md)

# FILE-EdoTensei

FILE-EdoTensei는 Linux 환경에 초점을 맞춘 C++17 포렌식 파일 복구 도구입니다.
단일 볼륨·MBR·UEFI GPT 레이아웃의 파일시스템 메타데이터 해석(`NTFS`, `FAT32`, `exFAT`)과
단일 패스 Aho-Corasick raw 카빙, 제한된 두 조각 raw ZIP/ZIP64 재조립, 포맷별 구조·무결성
검증을 결합해 원본 바이트 그대로 원자적으로 복구하며, 모든 판정 근거를 스트리밍 JSON Lines
보고서로 기록합니다.

본 도구는 최선형(best-effort) 복구 소프트웨어입니다. 높은 신뢰도 점수나 검증 증거는
후보 순위화와 필터링을 위한 정보이며, 복구된 파일의 완전성이나 포렌식 진본성을 보증하지
않습니다.

![C++17](https://img.shields.io/badge/C%2B%2B17-%2300599C.svg?style=for-the-badge&logo=cplusplus&logoColor=white) ![CMake](https://img.shields.io/badge/CMake-%23008FBA.svg?style=for-the-badge&logo=cmake&logoColor=white) ![Ubuntu](https://img.shields.io/badge/Ubuntu-%23E95420.svg?style=for-the-badge&logo=ubuntu&logoColor=white) ![Linux](https://img.shields.io/badge/Linux-%23FCC624.svg?style=for-the-badge&logo=linux&logoColor=black)

## 지원 범위

| 구분 | 지원 내용 |
| --- | --- |
| **파일 포맷** | `JPEG`, `PNG`, `PDF`, `ZIP`/`ZIP64`, `DOCX`, `XLSX`, `PPTX`, `HWPX` |
| **파티션 레이아웃** | 단일 볼륨(오프셋 0), `MBR` 주 파티션, `UEFI GPT`(512/4096B 섹터, 헤더·배열 IEEE CRC32 검증, Backup GPT 폴백) |
| **파일시스템** | `NTFS`(resident·nonresident·단편화·sparse·MFT fixup), `FAT32`(활성/삭제, LFN/8.3, 28비트 체인, 0-FAT 연속 폴백), `exFAT`(활성/삭제, 11섹터 부트 체크섬 + Backup Boot 폴백, `NoFatChain`, 32비트 체인, sparse tail) |
| **raw 단편화 복구** | 512바이트 섹터 경계 기준 정방향·역방향 두 조각 raw ZIP/ZIP64/Office/HWPX 재조립(압축 스트림·로컬 헤더·중앙 디렉터리 내부 분할 포함) |
| **운영 안전성** | 입력 읽기 전용 열기, 입력·출력·보고서 경로 충돌 검사, 임시 파일 + `fsync` + 원자적 `rename` 게시, `SIGINT`/`SIGTERM` 협조적 취소, 메모리 상한 및 후보별 예산 격리 |

## 빌드 및 테스트

C++17 컴파일러, CMake(>= 3.10), `zlib` 개발 패키지(Debian/Ubuntu 기준 `zlib1g-dev`)가
필요합니다. 통합 테스트에는 Python 3(`python3-lxml`, 실제 `mkfs.fat` 테스트 시
`dosfstools`·`mtools`)를 사용합니다.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

실행 파일은 `app/FILEEdo`에 생성됩니다. ASan·UBSan·LeakSanitizer 빌드도 지원합니다.

```bash
cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DFILEEDO_ENABLE_SANITIZERS=ON
cmake --build build-sanitize -j
ctest --test-dir build-sanitize --output-on-failure
```

### 선택형 벤치마크 및 대용량 검증

실행 시간이나 임시 저장 공간 요구량 때문에 기본 CTest에서 분리된 검증 스크립트입니다.

```bash
# 희소(sparse) 입력 스캐너 처리량 기준 측정
python3 test/benchmark.py ./app/FILEEdo

# 실제 비희소 4 GiB 초과 ZIP64 복구 검증 (/tmp 여유 공간 약 9 GiB 필요)
python3 test/p1_large_zip.py ./app/FILEEdo --result /tmp/large-zip-result.json

# 32 GB (32,000,000,000 B) 통합 복구 및 SIGINT 취소 지연 워크로드
python3 test/p5_workload.py ./app/FILEEdo --result /tmp/workload-32gb.json
```

## 사용법

```bash
# 기본 hybrid 복구 (직접/MBR/GPT 파일시스템 메타데이터 + raw 카빙 + 두 조각 ZIP 재조립)
./app/FILEEdo disk.img

# 빠른 포맷된 이미지에서 Office·HWPX 문서만 필터링해 복구하고 JSONL 보고서 기록
./app/FILEEdo --mode hybrid --formats docx,xlsx,pptx,hwpx \
  --output recovered --report recovery.jsonl disk.img

# 특정 파일시스템 메타데이터 전용 복구
./app/FILEEdo --mode fat32 --output recovered disk.img
./app/FILEEdo --mode exfat --output recovered disk.img
./app/FILEEdo --mode ntfs  --output recovered disk.img
```

개발·분석 시에는 읽기 전용 디스크 이미지를 권장하며, 블록 장치에 직접 접근할 때만 `sudo`를
사용하세요.

### CLI 옵션

```text
--output <directory>                복구 결과 저장 디렉터리 (기본값: 현재 디렉터리)
--report <path>                     스트리밍 JSON Lines 복구 보고서 경로
--mode raw|ntfs|fat32|exfat|fs|hybrid 복구 소스 선택 (기본값: hybrid)
--formats <csv>                     복구할 포맷 쉼표 목록 (jpeg,png,pdf,zip,docx,xlsx,pptx,hwpx)
--min-confidence <0-100>            신뢰도 임계값 미만 후보 제외
--time-limit <seconds>              전체 작업 마감 시간 (기본값: 7200; 0은 무제한)
--max-candidates <count>            후보 탐색 상한 (기본값: 100000)
--max-matches <count>               스캐너 매치 상한 (기본값: 1000000)
--zip-max-size <bytes>              ZIP 아카이브 최대 크기 (기본값: 64 GiB)
--zip-max-entries <count>           ZIP 엔트리 수 상한 (기본값: 100000)
--zip-max-directory <bytes>         ZIP 메타데이터 크기 상한 (기본값: 64 MiB)
--zip-max-uncompressed <bytes>      ZIP 압축 해제 총량 상한 (기본값: 128 GiB)
--no-reassembly                     두 조각 raw ZIP 재조립 비활성화
--reassembly-max-anchors <count>    인덱싱할 ZIP 앵커 수 상한 (기본값: 200000)
--reassembly-max-hypotheses <count> 두 조각 가설 쌍 상한 (기본값: 10000)
--reassembly-max-probes <count>     후보당 분할점 프로브 상한 (기본값: 4096)
--reassembly-max-reread <bytes>     후보당 재읽기 바이트 상한 (기본값: 64 MiB)
--reassembly-candidate-time-ms <ms> 후보당 재조립 시간 상한 (기본값: 5000; 0은 무제한)
--reassembly-time-limit <seconds>   재조립 단계 전체 시간 상한 (기본값: 0 = 자동 배분)
```

### 모드, 예산 배분, 취소 및 종료 코드

- **`hybrid` (기본값)**: 단일 볼륨·MBR·UEFI GPT 파티션을 탐색해 감지된 `NTFS`·`FAT32`·`exFAT`
  메타데이터 복구를 수행하고, 이어서 raw 카빙과 두 조각 ZIP 재조립을 실행합니다. 빠른 포맷으로
  비어 있는 새 파일시스템이 있어도 미할당 공간을 제외하지 않으므로 교차 포맷(`FAT32 ↔ exFAT`,
  `FAT32 ↔ FAT32`, `exFAT ↔ exFAT`) 환경에서도 살아남은 파일을 raw 및 두 조각 재조립으로
  복구합니다.
- **명시적 파일시스템 모드 (`ntfs`, `fat32`, `exfat`, `fs`)**: 파일시스템 메타데이터만
  해석하며, 일치하는 볼륨이 없으면 종료 코드 `1`로 실패합니다.
- **단계별 예산 배분과 우선 게시**: 검증이 끝난 연속·메타데이터 후보는 두 조각 재조립을
  시작하기 전에 먼저 디스크에 저장·동기화합니다. `--time-limit`가 설정되고
  `--reassembly-time-limit`가 `0`이면, 최종 추출·동기화를 위해 남은 시간의 20%(최대 300초)를
  유보한 나머지를 재조립 단계 예산으로 자동 배분합니다.
- **협조적 취소**: `SIGINT`·`SIGTERM` 수신 시 진행 중인 임시 파일(`.tmp`)을 정리하고 이미
  완료된 파일은 보존한 채 `stop_reason: "cancelled"` 요약을 보고서에 기록하고 종료합니다.
- **종료 코드**:
  - `0`: 오류나 예산 초과 없이 전체 작업 완료
  - `1`: 런타임 오류, 경로 충돌, 명시적 모드의 볼륨 미감지, I/O 또는 보고서 쓰기 실패
  - `2`: 잘못된 CLI 인자
  - `3`: 시간·자원 한도 도달 또는 취소로 인한 불완전 종료

## 아키텍처

- **`VolumeScanner`**: 단일 볼륨(오프셋 0), MBR 주 파티션, UEFI GPT 파티션(헤더 및 파티션
  배열 IEEE CRC32 검증, Backup GPT 폴백 포함)을 공통 `VolumeSlice`로 탐색합니다.
- **파일시스템 reader (`NTFSReader`, `Fat32Reader`, `ExfatReader`)**: 볼륨 구조·산술
  오버플로우·체크섬·체인 무결성(MFT fixup, FAT32 28비트 루프/범위 검사, exFAT 11섹터 부트
  체크섬·Backup Boot 폴백·엔트리 세트 체크섬, `NoFatChain`, sparse tail)을 검증하고
  extent 기반 후보를 생성해 `FormatRegistry`로 전달합니다.
- **`Searcher`**: L1 캐시 상주 평탄 `uint16_t` 전이표(최상위 비트에 출력 여부 패킹,
  상태 수 32,767 초과 시 `uint32_t` 폴백)를 사용하는 상태 유지형 Aho-Corasick 스캐너입니다.
  4 MiB 읽기 버퍼 경계를 가로지르는 64비트 절대 오프셋 매칭과 4,096바이트 단위 예산 검사를
  수행합니다.
- **`CandidateReader` & `PhysicalCoverage`**: 연속·resident·단편화·sparse 구간에 대해 경계가
  검증된 논리 읽기를 제공합니다. 겹침 제거는 조각 사이 공백을 메우지 않고 실제 물리 extent만
  추적하며, 동점 시 검증된 메타데이터 후보를 우선합니다.
- **`FormatRegistry` & `FormatCarver`**: `RecoveryCandidate`, `ValidationResult`,
  `RecoveryResult`를 공통 계약으로 사용합니다. JPEG 마커, PNG 청크·CRC, PDF 버전·EOF·xref,
  ZIP/ZIP64 레코드·스트림·CRC 검증을 각 모듈로 분리했습니다.
- **`ZipReassembler`**: 단일 raw 스캔 중 수집한 ZIP 앵커를 기반으로 미복구 로컬 헤더와
  종료 레코드를 비겹침 정·역방향 두 조각 가설로 묶고, 512바이트 섹터 분할점을 탐색합니다.
  Store는 윈도우 CRC32 + `crc32_combine`, Deflate는 주소 안정 `inflateCopy` 체크포인트와
  `k_fail` 역방향 탐색을 사용하며, 모든 후보는 게시 전 `ZipCarver` 전체 검증을 통과해야 합니다.
- **`classifyZipPackage`**: 전체 ZIP/ZIP64 검증 통과 후 제한된 크기 내에서 패키지 메타데이터
  (`_rels/.rels`, `[Content_Types].xml`, `mimetype`, `version.xml`, `META-INF/container.xml`,
  `.hpf`)와 주 문서 XML 루트를 검사해 `docx`, `xlsx`, `pptx`, `hwpx`로 분류합니다.
  충돌·모호·미지원 Office 하위 유형은 경고를 남기고 `.zip`으로 유지합니다.
- **원자적 출력**: 수락된 후보만 `*.tmp`에 완전히 기록·`fsync`한 뒤 `recovered_<offset>.<ext>`로
  원자적 이름 변경합니다. 기존 파일은 덮어쓰지 않고 `_1`, `_2` 접미사를 결정적으로 부여합니다.

새 포맷을 추가하려면 `FormatCarver`를 구현(패턴 등록 및 논리 읽기 기반 `validateContent`)하고
디스크립터 최대 크기를 지정한 뒤 `FormatRegistry`에 등록하면 됩니다.

## 보고서 스키마 (JSON Lines)

`--report <path>` 지정 시 후보당 JSON 객체 1줄과 마지막 `summary` 레코드 1줄을 기록합니다
(`report_version: 1`, 기존 필드 의미를 보존하는 추가 확장 방식).

- **후보 레코드 필드**: `record_type`, `report_version`, `input`(`path`, `size`), `offset`,
  `format`, `source_name`, `method`(`raw_contiguous`, `raw_reassembled`, `ntfs_metadata`,
  `fat32_metadata`, `exfat_metadata`), `accepted`, `output_path`, `byte_count`,
  `validated_length`, `skipped`, `stop_reason`, `confidence`, `validation`(`valid`,
  `truncated`, `invalid`, `not_validated`), `truncation_reason`, `extents`, `evidence`,
  `warnings`.
- **요약 레코드 필드**: `accepted`, `rejected`, `errors`, `skipped`, `discovered`, `matches`,
  `raw_scanned_bytes`, `output_bytes`, `raw_scan_performed`, `raw_scan_complete`,
  `elapsed_ms`, `reassembly_anchors`, `reassembly_hypotheses`, `reassembly_probes`,
  `reassembly_reread_bytes`, `reassembly_recovered`, `reassembly_unresolved`, `complete`,
  `stop_reason`.
- **주요 `stop_reason` 값**:
  - 전역/탐색: `time_limit`, `cancelled`, `candidate_limit`, `match_limit`,
    `metadata_record_limit`, `io_error`
  - ZIP 자원 제한: `zip_archive_size_limit`, `zip_entry_limit`,
    `zip_directory_size_limit`, `zip_uncompressed_size_limit`
  - 재조립 자원 제한: `reassembly_anchor_limit`, `reassembly_hypothesis_limit`,
    `reassembly_probe_limit`, `reassembly_reread_limit`,
    `reassembly_candidate_time_limit`, `reassembly_time_limit`

신뢰도는 헤더 유효성, 구조 파싱, 종료 마커, 체크섬/CRC, 교차 참조 증거, 파일시스템
메타데이터 일관성 등의 명명된 기여도를 합산해 `0–100`으로 정규화합니다. 절단되었거나
검증이 완료되지 않은 ZIP/Office/HWPX 후보는 부분 복구로 게시하지 않습니다.

## 검증 기록

기능별 지원 범위, 검증 절차, 실측 결과는 `docs/`에 정리되어 있습니다.

- [`docs/zip-validation.md`](docs/zip-validation.md) — 연속 ZIP/ZIP64 검증 및 실제 비희소 4 GiB 초과 아카이브 복구(4.296 GB SHA-256 일치, 50.3 s, 최대 RSS 21.4 MiB)
- [`docs/zip-two-fragment-reassembly.md`](docs/zip-two-fragment-reassembly.md) — 두 조각 raw ZIP 재조립, `inflateCopy`/`crc32_combine` 탐색 비용 및 예산 격리
- [`docs/office-hwpx-classification.md`](docs/office-hwpx-classification.md) — OOXML(`docx`, `xlsx`, `pptx`) 및 `hwpx` 패키지 분류와 위조·모호성 처리
- [`docs/filesystem-recovery.md`](docs/filesystem-recovery.md) — 직접/MBR/GPT 볼륨 탐색, NTFS/FAT32/exFAT 메타데이터 복구 및 교차 포맷 raw 폴백
- [`docs/workload-benchmark-and-hardening.md`](docs/workload-benchmark-and-hardening.md) — 512 MiB 밀집(1.47 s, 최대 RSS 8.4 MiB) 및 32 GB 통합 워크로드(72.2 s, 422.5 MiB/s, 최대 RSS 8.3 MiB, `SIGINT` 취소 지연 1.51 ms)
- [`docs/benchmark.md`](docs/benchmark.md) — 희소 입력 스캐너 처리량 기준(~323–423 MiB/s Release)

## 알려진 제한 사항

- JPEG, PNG, PDF의 raw 카빙은 연속 배치를 가정합니다. raw ZIP/ZIP64/Office/HWPX 카빙은
  연속 배치와 512바이트 섹터 경계의 두 조각 재조립을 지원하며, 세 조각 이상 또는 압축
  스트림 내부의 임의 바이트 분할은 지원하지 않습니다.
- NTFS attribute list, 압축 스트림, 암호화 스트림은 거부합니다.
- ZIP은 단일 볼륨 Store/Deflate, classic/ZIP64 레코드, 서명 유무 data descriptor를
  지원합니다. 암호화, 분할 압축, SFX, 패치, 전자서명, 기타 압축 방식은 지원하지 않습니다.
  매크로·서식 파일(`.docm`, `.dotx`, `.xlsm`, `.pptm`) 및 모호하거나 충돌하는 패키지는
  `.zip` 확장자를 유지하며, 내부 파일을 디스크에 압축 해제하지 않습니다.
- 메타데이터가 남아 있어도 삭제된 클러스터가 이미 덮어쓰여졌을 수 있습니다.
- PDF 검증은 ISO 32000 전체 파서가 아닌 구조 증거 기반 검사입니다.
- 로컬 벤치마크는 실제 물리 USB 매체가 아닌 로컬 스토리지 디스크 이미지 기준이며,
  데스크톱 GUI 응용프로그램(Word·Excel·PowerPoint·한글)에서의 열림 확인은 헤드리스
  Linux CI와 별도로 검증합니다.
- 마운트된 라이브 장치에서 직접 복구하면 파일시스템 쓰기와 경합할 수 있으므로 가능한 한
  읽기 전용 이미지로 작업하세요.

디스크 이미지, 복구된 사용자 데이터, 생성된 테스트 출력물은 저장소에 커밋하지 마세요.
