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
constexpr uint32_t fat32Mask = 0x0fffffffU;
constexpr uint32_t fat32Bad = 0x0ffffff7U;
constexpr uint32_t fat32EocMin = 0x0ffffff8U;
constexpr uint64_t maxFat32DirClusters = 65536;
constexpr uint64_t maxFat32EntriesScanned = 1000000;
constexpr unsigned maxFat32DirDepth = 64;

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t le32(const uint8_t* p) {
    return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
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

uint8_t shortNameChecksum(const uint8_t* shortName11) {
    uint8_t sum = 0;
    for (size_t i = 0; i < 11; ++i) {
        sum = static_cast<uint8_t>(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + shortName11[i]);
    }
    return sum;
}

std::string decodeShortName(const uint8_t* entry, bool deleted) {
    auto clean = [](uint8_t c) -> char {
        return (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '_';
    };
    std::string base;
    for (size_t i = 0; i < 8; ++i) {
        if (i == 0 && deleted) base.push_back('_');
        else base.push_back(clean(entry[i]));
    }
    while (!base.empty() && base.back() == ' ') base.pop_back();
    std::string ext;
    for (size_t i = 8; i < 11; ++i) ext.push_back(clean(entry[i]));
    while (!ext.empty() && ext.back() == ' ') ext.pop_back();
    return ext.empty() ? base : (base + "." + ext);
}

std::string decodeLfnPart(const uint8_t* entry) {
    static constexpr size_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    std::string part;
    for (size_t off : offsets) {
        const uint16_t ch = le16(entry + off);
        if (ch == 0x0000 || ch == 0xffff) break;
        if (ch >= 0x20 && ch < 0x7f) part.push_back(static_cast<char>(ch));
        else part.push_back('_');
    }
    return part;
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

bool Fat32Reader::followClusterChain(const std::function<bool(uint32_t, uint32_t&)>& readFat,
                                     uint32_t firstCluster, uint32_t maxCluster,
                                     uint64_t neededClusters, std::vector<uint32_t>& chain,
                                     std::string& error) {
    chain.clear();
    error.clear();
    if (firstCluster < 2 || firstCluster > maxCluster) {
        error = "FAT32 starting cluster out of range";
        return false;
    }
    const uint64_t cap = neededClusters == 0 ? maxFat32DirClusters : neededClusters;
    std::unordered_set<uint32_t> visited;
    uint32_t current = firstCluster;
    while (true) {
        if (!visited.insert(current).second) {
            error = "FAT32 cluster chain loop detected";
            chain.clear();
            return false;
        }
        chain.push_back(current);
        uint32_t rawNext = 0;
        if (!readFat(current, rawNext)) {
            error = "failed reading FAT32 table entry";
            chain.clear();
            return false;
        }
        const uint32_t next = rawNext & fat32Mask;
        if (next >= fat32EocMin) {
            if (neededClusters > 0 && chain.size() < neededClusters) {
                error = "FAT32 cluster chain ended before file size";
                chain.clear();
                return false;
            }
            return true;
        }
        if (next == fat32Bad) {
            error = "FAT32 chain references bad cluster";
            chain.clear();
            return false;
        }
        if (next < 2 || next > maxCluster) {
            error = "FAT32 chain cluster out of range";
            chain.clear();
            return false;
        }
        if (neededClusters > 0 && chain.size() >= neededClusters) {
            // File size already satisfied; stop without over-allocating beyond logical length.
            return true;
        }
        if (chain.size() >= cap) {
            error = "FAT32 directory cluster chain exceeded bound";
            chain.clear();
            return false;
        }
        current = next;
    }
}

bool Fat32Reader::detectVolumeAt(const ImageReader& image, uint64_t volumeOffset, uint64_t volumeLength,
                                 std::string& error) {
    detected_ = false;
    error.clear();
    if (volumeOffset > image.size() || volumeLength < 512 || volumeLength > image.size() - volumeOffset) {
        error = "FAT32 volume bounds outside image";
        return false;
    }
    std::array<uint8_t, 512> boot{};
    if (!image.readExact(volumeOffset, boot.data(), boot.size(), error)) return false;
    if (boot[510] != 0x55 || boot[511] != 0xaa) {
        error = "missing FAT32 boot signature";
        return false;
    }
    if (std::memcmp(boot.data() + 3, "NTFS    ", 8) == 0 ||
        std::memcmp(boot.data() + 3, "EXFAT   ", 8) == 0) {
        error = "not a FAT32 boot sector";
        return false;
    }

    const uint16_t bps = le16(boot.data() + 11);
    const uint8_t spc = boot[13];
    const uint16_t reserved = le16(boot.data() + 14);
    const uint8_t numFats = boot[16];
    const uint16_t rootEntries = le16(boot.data() + 17);
    const uint16_t total16 = le16(boot.data() + 19);
    const uint16_t fatSize16 = le16(boot.data() + 22);
    const uint32_t total32 = le32(boot.data() + 32);
    const uint32_t fatSize32 = le32(boot.data() + 36);
    const uint32_t rootCluster = le32(boot.data() + 44);

    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0 ||
        spc == 0 || spc > 128 || (spc & (spc - 1)) != 0 ||
        reserved == 0 || numFats == 0 || numFats > 2 ||
        rootEntries != 0 || fatSize16 != 0 || fatSize32 == 0) {
        error = "invalid FAT32 BPB geometry";
        return false;
    }
    const uint64_t totalSectors = (total16 != 0) ? total16 : total32;
    uint64_t fatTotalSectors = 0, dataStartSector = 0;
    if (!mulSafe(numFats, fatSize32, fatTotalSectors) ||
        !addSafe(reserved, fatTotalSectors, dataStartSector) ||
        totalSectors <= dataStartSector) {
        error = "FAT32 FAT/total sector layout invalid";
        return false;
    }
    const uint64_t dataSectors = totalSectors - dataStartSector;
    const uint64_t clusterCount64 = dataSectors / spc;
    const bool hasFat32Label = std::memcmp(boot.data() + 82, "FAT32   ", 8) == 0;
    if (clusterCount64 < 2 || clusterCount64 > 0x0ffffff4ULL ||
        (clusterCount64 < 65525 && !hasFat32Label)) {
        error = "FAT32 cluster count out of valid range";
        return false;
    }
    if (rootCluster < 2 || rootCluster >= clusterCount64 + 2) {
        error = "FAT32 root cluster out of range";
        return false;
    }

    uint64_t fatRelOff = 0, fatBytes = 0, dataRelOff = 0, clusterSize64 = 0, totalBytes = 0;
    if (!mulSafe(reserved, bps, fatRelOff) ||
        !mulSafe(fatSize32, bps, fatBytes) ||
        !mulSafe(dataStartSector, bps, dataRelOff) ||
        !mulSafe(bps, spc, clusterSize64) ||
        !mulSafe(totalSectors, bps, totalBytes)) {
        error = "FAT32 byte offset overflow";
        return false;
    }
    if (totalBytes > volumeLength || fatRelOff > volumeLength || fatBytes > volumeLength - fatRelOff) {
        error = "FAT32 structures exceed volume length";
        return false;
    }
    uint64_t requiredFatBytes = 0;
    if (!mulSafe(clusterCount64 + 2, 4ULL, requiredFatBytes) || requiredFatBytes > fatBytes) {
        error = "FAT32 table smaller than declared cluster count";
        return false;
    }

    volumeOffset_ = volumeOffset;
    volumeLength_ = volumeLength;
    fatOffset_ = volumeOffset + fatRelOff;
    fatBytes_ = fatBytes;
    dataOffset_ = volumeOffset + dataRelOff;
    bytesPerSector_ = bps;
    sectorsPerCluster_ = spc;
    clusterSize_ = static_cast<uint32_t>(clusterSize64);
    clusterCount_ = static_cast<uint32_t>(clusterCount64);
    rootCluster_ = rootCluster;
    detected_ = true;
    return true;
}

bool Fat32Reader::readFatEntry(const ImageReader& image, uint32_t cluster, uint32_t& value) const {
    uint64_t byteOff = 0;
    if (!mulSafe(cluster, 4ULL, byteOff) || byteOff + 4 > fatBytes_) return false;
    std::array<uint8_t, 4> raw{};
    std::string error;
    if (!image.readExact(fatOffset_ + byteOff, raw.data(), raw.size(), error)) return false;
    value = le32(raw.data());
    return true;
}

bool Fat32Reader::clusterToOffset(uint32_t cluster, uint64_t& offset) const {
    if (cluster < 2 || cluster >= clusterCount_ + 2) return false;
    uint64_t delta = 0;
    if (!mulSafe(static_cast<uint64_t>(cluster - 2), clusterSize_, delta)) return false;
    if (!addSafe(dataOffset_, delta, offset)) return false;
    return offset <= volumeOffset_ + volumeLength_ && clusterSize_ <= (volumeOffset_ + volumeLength_) - offset;
}

std::vector<RecoveryCandidate> Fat32Reader::findCandidates(const ImageReader& image,
                                                           const FormatRegistry& registry,
                                                           std::string& error,
                                                           WorkBudget* budget) const {
    error.clear();
    std::vector<RecoveryCandidate> candidates;
    if (!detected_) {
        error = "FAT32 volume was not detected";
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
        unsigned depth = 0;
        std::string prefix;
    };
    std::vector<DirTask> stack;
    stack.push_back({rootCluster_, 0, ""});
    visitedDirs.insert(rootCluster_);

    std::vector<uint8_t> clusterBuf(clusterSize_);

    while (!stack.empty()) {
        if (budget && !budget->discoveryAllowed()) break;
        const DirTask task = stack.back();
        stack.pop_back();

        std::vector<uint32_t> dirChain;
        std::string chainErr;
        if (!followClusterChain(readFat, task.cluster, maxCluster, 0, dirChain, chainErr)) {
            continue;
        }

        // Track LFN pieces preceding a short entry.
        std::vector<std::pair<uint8_t, std::string>> lfnParts;
        uint8_t lfnChecksum = 0;
        bool lfnActive = false;
        bool endOfDir = false;

        for (uint32_t dirCluster : dirChain) {
            if (endOfDir || (budget && !budget->discoveryAllowed())) break;
            uint64_t dirOffset = 0;
            if (!clusterToOffset(dirCluster, dirOffset)) break;
            std::string readErr;
            if (!image.readExact(dirOffset, clusterBuf.data(), clusterBuf.size(), readErr)) {
                error = readErr;
                return candidates;
            }
            for (size_t pos = 0; pos + 32 <= clusterBuf.size(); pos += 32) {
                if (budget && (entriesScanned % 1024 == 0) && !budget->discoveryAllowed()) break;
                if (++entriesScanned > maxFat32EntriesScanned) {
                    if (budget) budget->stopDiscovery(StopReason::MetadataLimit);
                    endOfDir = true;
                    break;
                }
                const uint8_t* entry = clusterBuf.data() + pos;
                if (entry[0] == 0x00) {
                    endOfDir = true;
                    break;
                }
                const uint8_t attr = entry[11];
                const bool deleted = (entry[0] == 0xe5);

                if (attr == 0x0f) {
                    if (deleted) {
                        lfnActive = false;
                        lfnParts.clear();
                        continue;
                    }
                    const uint8_t ord = entry[0];
                    const uint8_t seq = ord & 0x1fU;
                    if (seq >= 1 && seq <= 20) {
                        if (ord & 0x40U) {
                            lfnParts.clear();
                            lfnChecksum = entry[13];
                            lfnActive = true;
                        }
                        if (lfnActive && entry[13] == lfnChecksum) {
                            lfnParts.emplace_back(seq, decodeLfnPart(entry));
                        } else {
                            lfnActive = false;
                            lfnParts.clear();
                        }
                    } else {
                        lfnActive = false;
                        lfnParts.clear();
                    }
                    continue;
                }

                std::string name;
                if (!deleted && lfnActive && !lfnParts.empty() && shortNameChecksum(entry) == lfnChecksum) {
                    std::sort(lfnParts.begin(), lfnParts.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
                    for (const auto& part : lfnParts) name += part.second;
                } else {
                    name = decodeShortName(entry, deleted);
                }
                lfnActive = false;
                lfnParts.clear();

                // Skip volume labels and dot entries.
                if (attr & 0x08U) continue;
                if (name == "." || name == "..") continue;

                const uint32_t firstCluster =
                    (static_cast<uint32_t>(le16(entry + 20)) << 16) | le16(entry + 26);
                const uint32_t fileSize = le32(entry + 28);
                const std::string fullPath = task.prefix.empty() ? name : (task.prefix + "/" + name);

                if (attr & 0x10U) {
                    // Subdirectory: traverse active directories (avoid loops and depth explosion).
                    if (!deleted && task.depth + 1 < maxFat32DirDepth &&
                        firstCluster >= 2 && firstCluster <= maxCluster &&
                        visitedDirs.insert(firstCluster).second) {
                        stack.push_back({firstCluster, task.depth + 1, fullPath});
                    }
                    continue;
                }

                if (fileSize == 0 || firstCluster < 2 || firstCluster > maxCluster) continue;
                const uint64_t neededClusters = (static_cast<uint64_t>(fileSize) + clusterSize_ - 1) / clusterSize_;

                RecoveryCandidate cand;
                bool contiguousFallback = false;

                uint32_t firstFatRaw = 0;
                if (!readFatEntry(image, firstCluster, firstFatRaw)) continue;
                const uint32_t firstFat = firstFatRaw & fat32Mask;

                if (firstFat == 0) {
                    if (!deleted) continue; // Active file with zero FAT entry is inconsistent.
                    // Deleted FAT32 files typically have their FAT entries zeroed; try contiguous layout.
                    if (neededClusters > (maxCluster - firstCluster + 1)) continue;
                    uint64_t startOff = 0;
                    if (!clusterToOffset(firstCluster, startOff)) continue;
                    if (fileSize > (volumeOffset_ + volumeLength_) - startOff) continue;
                    cand.extents.push_back({startOff, fileSize, false});
                    contiguousFallback = true;
                } else {
                    std::vector<uint32_t> fileChain;
                    std::string fileChainErr;
                    if (!followClusterChain(readFat, firstCluster, maxCluster, neededClusters,
                                            fileChain, fileChainErr)) {
                        continue;
                    }
                    uint64_t remaining = fileSize;
                    bool ok = true;
                    for (uint32_t c : fileChain) {
                        uint64_t off = 0;
                        if (!clusterToOffset(c, off)) { ok = false; break; }
                        const uint64_t take = std::min<uint64_t>(remaining, clusterSize_);
                        appendCoalescedExtent(cand.extents, off, take);
                        remaining -= take;
                        if (remaining == 0) break;
                    }
                    if (!ok || remaining != 0 || cand.extents.empty()) continue;
                }

                cand.logicalSize = fileSize;
                CandidateReader reader(image, cand, budget);
                if (!reader.valid()) continue;
                cand.formatId = registry.identify(reader);
                if (cand.formatId.empty()) continue;

                cand.method = RecoveryMethod::Fat32Metadata;
                cand.startOffset = cand.extents.front().offset;
                cand.sourceName = fullPath;
                if (deleted) {
                    cand.evidence.push_back({"fat32_deleted_record", contiguousFallback ? 20 : 25,
                                             "deleted FAT32 directory entry"});
                } else {
                    cand.evidence.push_back({"fat32_active_record", 25, "FAT32 directory entry"});
                }
                if (contiguousFallback) {
                    cand.evidence.push_back({"fat32_contiguous_fallback", 15,
                                             "zeroed FAT entry; contiguous extent from first cluster"});
                } else {
                    cand.evidence.push_back({"fat32_extent_consistency", 20,
                                             std::to_string(fileSize) + " bytes across " +
                                             std::to_string(cand.extents.size()) + " extent(s)"});
                }

                if (budget && !budget->claimCandidate()) return candidates;
                candidates.push_back(std::move(cand));
            }
        }
    }
    return candidates;
}
