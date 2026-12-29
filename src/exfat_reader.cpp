#include "fs_readers.hpp"

#include "candidate_reader.hpp"
#include "format_carver.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

namespace {
constexpr uint32_t exfatBad = 0xfffffff7U;
constexpr uint32_t exfatEoc = 0xffffffffU;
constexpr uint64_t maxExfatDirClusters = 65536;
constexpr uint64_t maxExfatEntriesScanned = 1000000;
constexpr unsigned maxExfatDirDepth = 64;

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t le32(const uint8_t* p) {
    return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}
uint64_t le64(const uint8_t* p) {
    return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

bool addSafe(uint64_t a, uint64_t b, uint64_t& out) {
    if (b > std::numeric_limits<uint64_t>::max() - a) return false;
    out = a + b;
    return true;
}

bool mulSafe(uint64_t a, uint64_t b, uint64_t& out) {
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a) return false;
    out = a * b;
    return true;
}

void appendCoalescedExtent(std::vector<Extent>& extents, uint64_t offset, uint64_t length) {
    if (length == 0) return;
    if (!extents.empty() && !extents.back().sparse &&
        extents.back().offset + extents.back().length == offset) {
        extents.back().length += length;
    } else {
        extents.push_back({offset, length, false});
    }
}
} // namespace

uint32_t ExfatReader::bootChecksum(const uint8_t* elevenSectors, size_t bytesPerSector) {
    uint32_t checksum = 0;
    const size_t totalBytes = 11 * bytesPerSector;
    for (size_t i = 0; i < totalBytes; ++i) {
        if (i == 106 || i == 107 || i == 112) continue;
        checksum = ((checksum & 1U) ? 0x80000000U : 0U) + (checksum >> 1) + elevenSectors[i];
    }
    return checksum;
}

uint16_t ExfatReader::entrySetChecksum(const uint8_t* entries, size_t entryCount, bool restoreInUse) {
    uint16_t sum = 0;
    const size_t totalBytes = entryCount * 32;
    for (size_t i = 0; i < totalBytes; ++i) {
        if (i == 2 || i == 3) continue;
        uint8_t byte = entries[i];
        if (restoreInUse && (i % 32 == 0)) byte |= 0x80U;
        sum = static_cast<uint16_t>(((sum & 1U) ? 0x8000U : 0U) + (sum >> 1) + byte);
    }
    return sum;
}

bool ExfatReader::followFatChain(const std::function<bool(uint32_t, uint32_t&)>& readFat,
                                 uint32_t firstCluster, uint32_t maxCluster,
                                 uint64_t neededClusters, std::vector<uint32_t>& chain,
                                 std::string& error) {
    chain.clear();
    error.clear();
    if (firstCluster < 2 || firstCluster > maxCluster) {
        error = "exFAT starting cluster out of range";
        return false;
    }
    const uint64_t cap = neededClusters == 0 ? maxExfatDirClusters : neededClusters;
    std::unordered_set<uint32_t> visited;
    uint32_t current = firstCluster;
    while (true) {
        if (!visited.insert(current).second) {
            error = "exFAT cluster chain loop detected";
            chain.clear();
            return false;
        }
        chain.push_back(current);
        uint32_t next = 0;
        if (!readFat(current, next)) {
            error = "failed reading exFAT FAT entry";
            chain.clear();
            return false;
        }
        if (next == exfatEoc) {
            if (neededClusters > 0 && chain.size() < neededClusters) {
                error = "exFAT cluster chain ended before data length";
                chain.clear();
                return false;
            }
            return true;
        }
        if (next == exfatBad) {
            error = "exFAT chain references bad cluster";
            chain.clear();
            return false;
        }
        if (next < 2 || next > maxCluster) {
            error = "exFAT chain cluster out of range";
            chain.clear();
            return false;
        }
        if (neededClusters > 0 && chain.size() >= neededClusters) {
            return true;
        }
        if (chain.size() >= cap) {
            error = "exFAT directory chain exceeded bound";
            chain.clear();
            return false;
        }
        current = next;
    }
}

bool ExfatReader::parseBootRegion(const ImageReader& image, uint64_t regionOffset,
                                  uint64_t volumeOffset, uint64_t volumeLength, std::string& error) {
    error.clear();
    if (regionOffset > image.size() || image.size() - regionOffset < 512) {
        error = "exFAT boot sector outside image";
        return false;
    }
    std::array<uint8_t, 512> sector0{};
    if (!image.readExact(regionOffset, sector0.data(), sector0.size(), error)) return false;

    if (sector0[0] != 0xeb || sector0[1] != 0x76 || sector0[2] != 0x90 ||
        std::memcmp(sector0.data() + 3, "EXFAT   ", 8) != 0 ||
        sector0[510] != 0x55 || sector0[511] != 0xaa) {
        error = "not an exFAT boot sector";
        return false;
    }
    for (size_t i = 11; i < 64; ++i) {
        if (sector0[i] != 0) {
            error = "exFAT MustBeZero region is non-zero";
            return false;
        }
    }

    const uint8_t bpsShift = sector0[108];
    const uint8_t spcShift = sector0[109];
    const uint8_t numFats = sector0[110];
    if (bpsShift < 9 || bpsShift > 12 || static_cast<unsigned>(bpsShift) + spcShift > 25 ||
        (numFats != 1 && numFats != 2)) {
        error = "invalid exFAT sector/cluster shift or FAT count";
        return false;
    }
    const uint32_t bps = 1U << bpsShift;
    const uint32_t spc = 1U << spcShift;
    const uint32_t clusterSize = bps * spc;

    const uint64_t volSectors = le64(sector0.data() + 72);
    const uint32_t fatOffSectors = le32(sector0.data() + 80);
    const uint32_t fatLenSectors = le32(sector0.data() + 84);
    const uint32_t heapOffSectors = le32(sector0.data() + 88);
    const uint32_t clusterCount = le32(sector0.data() + 92);
    const uint32_t rootCluster = le32(sector0.data() + 96);

    if (volSectors < 24 || fatOffSectors < 24 || fatLenSectors == 0 ||
        clusterCount == 0 || clusterCount > 0xfffffff5U ||
        rootCluster < 2 || rootCluster > clusterCount + 1) {
        error = "invalid exFAT volume geometry";
        return false;
    }

    uint64_t allFatSectors = 0, fatEndSectors = 0, heapSectors = 0, heapEndSectors = 0;
    if (!mulSafe(numFats, fatLenSectors, allFatSectors) ||
        !addSafe(fatOffSectors, allFatSectors, fatEndSectors) ||
        heapOffSectors < fatEndSectors ||
        !mulSafe(clusterCount, spc, heapSectors) ||
        !addSafe(heapOffSectors, heapSectors, heapEndSectors) ||
        heapEndSectors > volSectors) {
        error = "exFAT layout overflow or out of bounds";
        return false;
    }

    uint64_t regionBytes = 0, volBytes = 0, fatRelBytes = 0, fatBytes = 0, heapRelBytes = 0;
    if (!mulSafe(12ULL, bps, regionBytes) ||
        !mulSafe(volSectors, bps, volBytes) ||
        !mulSafe(fatOffSectors, bps, fatRelBytes) ||
        !mulSafe(fatLenSectors, bps, fatBytes) ||
        !mulSafe(heapOffSectors, bps, heapRelBytes)) {
        error = "exFAT byte offset overflow";
        return false;
    }
    if (volBytes > volumeLength || regionOffset < volumeOffset ||
        regionBytes > (volumeOffset + volumeLength) - regionOffset) {
        error = "exFAT volume exceeds slice bounds";
        return false;
    }
    uint64_t requiredFatBytes = 0;
    if (!mulSafe(static_cast<uint64_t>(clusterCount) + 2, 4ULL, requiredFatBytes) ||
        requiredFatBytes > fatBytes) {
        error = "exFAT FAT length smaller than declared cluster count";
        return false;
    }

    // Validate 11-sector boot region checksum stored in sector 11.
    std::vector<uint8_t> bootRegion(static_cast<size_t>(regionBytes));
    if (!image.readExact(regionOffset, bootRegion.data(), bootRegion.size(), error)) return false;
    const uint32_t expected = bootChecksum(bootRegion.data(), bps);
    const size_t checksumSectorOff = 11 * static_cast<size_t>(bps);
    for (size_t off = 0; off < bps; off += 4) {
        if (le32(bootRegion.data() + checksumSectorOff + off) != expected) {
            error = "exFAT boot region checksum mismatch";
            return false;
        }
    }

    volumeOffset_ = volumeOffset;
    volumeLength_ = volumeLength;
    fatOffset_ = volumeOffset + fatRelBytes;
    fatBytes_ = fatBytes;
    clusterHeapOffset_ = volumeOffset + heapRelBytes;
    bytesPerSector_ = bps;
    clusterSize_ = clusterSize;
    clusterCount_ = clusterCount;
    rootCluster_ = rootCluster;
    detected_ = true;
    return true;
}

bool ExfatReader::detectVolumeAt(const ImageReader& image, uint64_t volumeOffset, uint64_t volumeLength,
                                 std::string& error) {
    detected_ = false;
    usedBackupBoot_ = false;
    error.clear();
    if (volumeOffset > image.size() || volumeLength < 24 * 512 || volumeLength > image.size() - volumeOffset) {
        error = "exFAT volume bounds outside image";
        return false;
    }
    if (parseBootRegion(image, volumeOffset, volumeOffset, volumeLength, error)) {
        return true;
    }
    // Try Backup Boot Region at sectors 12..23 (for sector sizes 512..4096).
    std::string primaryErr = error;
    for (uint64_t bps : {512ULL, 1024ULL, 2048ULL, 4096ULL}) {
        const uint64_t backupOff = volumeOffset + 12ULL * bps;
        if (24ULL * bps > volumeLength) continue;
        std::string backupErr;
        if (parseBootRegion(image, backupOff, volumeOffset, volumeLength, backupErr) &&
            bytesPerSector_ == bps) {
            usedBackupBoot_ = true;
            error.clear();
            return true;
        }
    }
    error = primaryErr;
    return false;
}

bool ExfatReader::readFatEntry(const ImageReader& image, uint32_t cluster, uint32_t& value) const {
    uint64_t byteOff = 0;
    if (!mulSafe(cluster, 4ULL, byteOff) || byteOff + 4 > fatBytes_) return false;
    std::array<uint8_t, 4> raw{};
    std::string error;
    if (!image.readExact(fatOffset_ + byteOff, raw.data(), raw.size(), error)) return false;
    value = le32(raw.data());
    return true;
}

bool ExfatReader::clusterToOffset(uint32_t cluster, uint64_t& offset) const {
    if (cluster < 2 || cluster > clusterCount_ + 1) return false;
    uint64_t delta = 0;
    if (!mulSafe(static_cast<uint64_t>(cluster - 2), clusterSize_, delta)) return false;
    if (!addSafe(clusterHeapOffset_, delta, offset)) return false;
    return offset <= volumeOffset_ + volumeLength_ && clusterSize_ <= (volumeOffset_ + volumeLength_) - offset;
}

std::vector<RecoveryCandidate> ExfatReader::findCandidates(const ImageReader& image,
                                                           const FormatRegistry& registry,
                                                           std::string& error,
                                                           WorkBudget* budget) const {
    error.clear();
    std::vector<RecoveryCandidate> candidates;
    if (!detected_) {
        error = "exFAT volume was not detected";
        return candidates;
    }

    const uint32_t maxCluster = clusterCount_ + 1;
    auto readFat = [&](uint32_t cluster, uint32_t& value) {
        return readFatEntry(image, cluster, value);
    };

    std::unordered_set<uint32_t> visitedDirs;
    uint64_t entriesScanned = 0;

    struct DirTask {
        uint32_t cluster = 0;
        uint64_t dataLength = 0;
        bool noFatChain = false;
        unsigned depth = 0;
        std::string prefix;
    };
    std::vector<DirTask> stack;
    stack.push_back({rootCluster_, 0, false, 0, ""});
    visitedDirs.insert(rootCluster_);

    while (!stack.empty()) {
        if (budget && !budget->discoveryAllowed()) break;
        const DirTask task = stack.back();
        stack.pop_back();

        std::vector<uint32_t> dirClusters;
        if (task.noFatChain) {
            const uint64_t needed = task.dataLength == 0 ? 0 : ((task.dataLength - 1) / clusterSize_) + 1;
            const uint64_t count = std::min<uint64_t>(maxExfatDirClusters, needed);
            if (count == 0 || task.cluster < 2 || count > (maxCluster - task.cluster + 1)) continue;
            dirClusters.reserve(static_cast<size_t>(count));
            for (uint64_t i = 0; i < count; ++i) dirClusters.push_back(static_cast<uint32_t>(task.cluster + i));
        } else {
            std::string chainErr;
            if (!followFatChain(readFat, task.cluster, maxCluster, 0, dirClusters, chainErr)) {
                continue;
            }
        }

        // Read directory stream bounded to dirClusters (typically 1-16 clusters) to handle entry sets crossing clusters.
        std::vector<uint8_t> dirBytes;
        const uint64_t maxDirBytes = 32ULL * 1024 * 1024;
        uint64_t loaded = 0;
        for (uint32_t c : dirClusters) {
            if (budget && !budget->discoveryAllowed()) break;
            if (loaded + clusterSize_ > maxDirBytes) break;
            uint64_t off = 0;
            if (!clusterToOffset(c, off)) break;
            const size_t prev = dirBytes.size();
            dirBytes.resize(prev + clusterSize_);
            std::string readErr;
            if (!image.readExact(off, dirBytes.data() + prev, clusterSize_, readErr)) {
                error = readErr;
                return candidates;
            }
            loaded += clusterSize_;
        }

        const size_t totalEntries = dirBytes.size() / 32;
        size_t idx = 0;
        while (idx < totalEntries) {
            if (budget && (entriesScanned % 1024 == 0) && !budget->discoveryAllowed()) break;
            if (++entriesScanned > maxExfatEntriesScanned) {
                if (budget) budget->stopDiscovery(StopReason::MetadataLimit);
                break;
            }
            const uint8_t* entry = dirBytes.data() + idx * 32;
            const uint8_t type = entry[0];
            if (type == 0x00) break; // End of directory

            if (type != 0x85 && type != 0x05) {
                ++idx;
                continue;
            }
            const bool deleted = (type == 0x05);
            const uint8_t secondaryCount = entry[1];
            const uint16_t storedChecksum = le16(entry + 2);
            const uint16_t fileAttrs = le16(entry + 4);
            const size_t setCount = static_cast<size_t>(secondaryCount) + 1;
            if (secondaryCount < 2 || secondaryCount > 18 || idx + setCount > totalEntries) {
                ++idx;
                continue;
            }

            const uint16_t rawSum = entrySetChecksum(entry, setCount, false);
            const bool checksumOk = (rawSum == storedChecksum) ||
                                    (deleted && entrySetChecksum(entry, setCount, true) == storedChecksum);
            if (!checksumOk) {
                ++idx;
                continue;
            }

            const uint8_t* streamExt = entry + 32;
            const uint8_t expectedStreamType = deleted ? 0x40 : 0xc0;
            const uint8_t expectedNameType = deleted ? 0x41 : 0xc1;
            if (streamExt[0] != expectedStreamType) {
                ++idx;
                continue;
            }

            const uint8_t secFlags = streamExt[1];
            const bool allocationPossible = (secFlags & 0x01U) != 0;
            const bool noFatChain = (secFlags & 0x02U) != 0;
            const uint8_t nameLength = streamExt[3];
            const uint64_t validDataLength = le64(streamExt + 8);
            const uint32_t firstCluster = le32(streamExt + 20);
            const uint64_t dataLength = le64(streamExt + 24);

            std::string name;
            bool namesOk = true;
            for (size_t s = 2; s < setCount; ++s) {
                const uint8_t* fn = entry + s * 32;
                if (fn[0] != expectedNameType) { namesOk = false; break; }
                for (size_t ch = 0; ch < 15 && name.size() < nameLength; ++ch) {
                    const uint16_t code = le16(fn + 2 + ch * 2);
                    if (code >= 0x20 && code < 0x7f) name.push_back(static_cast<char>(code));
                    else name.push_back('_');
                }
            }
            idx += setCount;
            if (!namesOk || name.empty() || !allocationPossible || validDataLength > dataLength) continue;

            const std::string fullPath = task.prefix.empty() ? name : (task.prefix + "/" + name);
            if (fileAttrs & 0x10U) {
                if (!deleted && task.depth + 1 < maxExfatDirDepth &&
                    firstCluster >= 2 && firstCluster <= maxCluster &&
                    visitedDirs.insert(firstCluster).second) {
                    stack.push_back({firstCluster, dataLength, noFatChain, task.depth + 1, fullPath});
                }
                continue;
            }

            if (dataLength == 0 || firstCluster < 2 || firstCluster > maxCluster) continue;
            const uint64_t allocatedBytes = validDataLength;
            const uint64_t neededClusters = allocatedBytes == 0
                ? 0
                : ((allocatedBytes - 1) / clusterSize_) + 1;

            RecoveryCandidate cand;
            bool contiguousFallback = false;

            if (allocatedBytes > 0) {
                if (noFatChain) {
                    if (neededClusters > (maxCluster - firstCluster + 1)) continue;
                    uint64_t startOff = 0;
                    if (!clusterToOffset(firstCluster, startOff)) continue;
                    if (allocatedBytes > (volumeOffset_ + volumeLength_) - startOff) continue;
                    cand.extents.push_back({startOff, allocatedBytes, false});
                } else {
                    uint32_t firstFat = 0;
                    if (!readFatEntry(image, firstCluster, firstFat)) continue;
                    if (firstFat == 0) {
                        if (!deleted) continue;
                        if (neededClusters > (maxCluster - firstCluster + 1)) continue;
                        uint64_t startOff = 0;
                        if (!clusterToOffset(firstCluster, startOff)) continue;
                        if (allocatedBytes > (volumeOffset_ + volumeLength_) - startOff) continue;
                        cand.extents.push_back({startOff, allocatedBytes, false});
                        contiguousFallback = true;
                    } else {
                        std::vector<uint32_t> fileChain;
                        std::string fileChainErr;
                        if (!followFatChain(readFat, firstCluster, maxCluster, neededClusters,
                                            fileChain, fileChainErr)) {
                            continue;
                        }
                        uint64_t remaining = allocatedBytes;
                        bool ok = true;
                        for (uint32_t c : fileChain) {
                            uint64_t off = 0;
                            if (!clusterToOffset(c, off)) { ok = false; break; }
                            const uint64_t take = std::min<uint64_t>(remaining, clusterSize_);
                            appendCoalescedExtent(cand.extents, off, take);
                            remaining -= take;
                            if (remaining == 0) break;
                        }
                        if (!ok || remaining != 0) continue;
                    }
                }
            }
            if (validDataLength < dataLength) {
                cand.extents.push_back({0, dataLength - validDataLength, true});
            }
            if (cand.extents.empty()) continue;

            cand.logicalSize = dataLength;
            CandidateReader reader(image, cand, budget);
            if (!reader.valid()) continue;
            cand.formatId = registry.identify(reader);
            if (cand.formatId.empty()) continue;

            cand.method = RecoveryMethod::ExfatMetadata;
            cand.startOffset = cand.extents.front().offset;
            cand.sourceName = fullPath;
            if (deleted) {
                cand.evidence.push_back({"exfat_deleted_record", contiguousFallback ? 20 : 25,
                                         "deleted exFAT directory entry set"});
            } else {
                cand.evidence.push_back({"exfat_active_record", 25, "exFAT directory entry set"});
            }
            if (noFatChain) {
                cand.evidence.push_back({"exfat_no_fat_chain", 20,
                                         std::to_string(dataLength) + " contiguous bytes (NoFatChain)"});
            } else if (contiguousFallback) {
                cand.evidence.push_back({"exfat_contiguous_fallback", 15,
                                         "zeroed FAT entry; contiguous extent from first cluster"});
            } else {
                cand.evidence.push_back({"exfat_extent_consistency", 20,
                                         std::to_string(dataLength) + " bytes across " +
                                         std::to_string(cand.extents.size()) + " extent(s)"});
            }

            if (budget && !budget->claimCandidate()) return candidates;
            candidates.push_back(std::move(cand));
        }
    }
    return candidates;
}
