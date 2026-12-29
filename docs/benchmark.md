# Scanner benchmark

Run the sparse scanner regression benchmark with:

```bash
python3 test/benchmark.py ./app/FILEEdo
```

## Release build (flat L1-resident transition table, 4 MiB scan buffer)

Recorded on Linux x86-64 (Intel Core i5-1135G7, GCC 13.3.0, Release build):

| Image size | Wall time | Throughput |
| ---: | ---: | ---: |
| 64 MiB | 0.152 s | 420.1 MiB/s |
| 256 MiB | 0.606 s | 422.8 MiB/s |
| 1024 MiB | 3.174 s | 322.7 MiB/s |

## Historical Debug baseline (2026-08-31)

| Image size | Wall time | Throughput |
| ---: | ---: | ---: |
| 64 MiB | 2.288 s | 28.0 MiB/s |
| 256 MiB | 8.802 s | 29.1 MiB/s |
| 1024 MiB | 35.291 s | 29.0 MiB/s |

Sparse zero-filled images measure raw scanner overhead only. For mixed dense and
32 GB (`32,000,000,000`-byte) recovery workloads including validation,
two-fragment reassembly, Office/HWPX classification, peak RSS, and cancellation
latency, see [`docs/workload-benchmark-and-hardening.md`](workload-benchmark-and-hardening.md).
