#include "zip_reassembler.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <utility>

static_assert(sizeof(z_off_t) >= 8, "64-bit z_off_t is required for crc32_combine");

void ZipAnchorIndex::record(const std::string& patternId, uint64_t offset, uint64_t maximumAnchors) {
    std::vector<uint64_t>* target = nullptr;
    if (patternId == "zip.local") target = &locals;
    else if (patternId == "zip.directory") target = &directories;
    else if (patternId == "zip.end") target = &ends;
    else if (patternId == "zip.zip64_end") target = &zip64Ends;
    else if (patternId == "zip.zip64_locator") target = &zip64Locators;
    else return;
    if (totalRecorded >= maximumAnchors) {
        truncated = true;
        return;
    }
    target->push_back(offset);
    ++totalRecorded;
}

void ZipAnchorIndex::finalize() {
    auto compact = [](std::vector<uint64_t>& values) {
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
    };
    compact(locals);
    compact(directories);
    compact(ends);
    compact(zip64Ends);
    compact(zip64Locators);
}

namespace {
constexpr uint32_t localSignature = 0x04034b50;
constexpr uint32_t centralSignature = 0x02014b50;
constexpr uint32_t endSignature = 0x06054b50;
constexpr uint32_t zip64Signature = 0x06064b50;
constexpr uint32_t locatorSignature = 0x07064b50;
constexpr uint32_t sentinel32 = 0xffffffffU;
constexpr size_t ioBlockSize = 64 * 1024;
constexpr size_t fastProbeSize = 4096;
constexpr size_t maxStoreWindowSectors = 262144; // 1 MiB of uint32_t prefix CRCs per window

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

bool alignUpSafe(uint64_t value, uint64_t step, uint64_t& out) {
    if (step == 0) return false;
    const uint64_t rem = value % step;
    if (rem == 0) {
        out = value;
        return true;
    }
    return addSafe(value, step - rem, out);
}

uint64_t alignDown(uint64_t value, uint64_t step) {
    return step == 0 ? value : value - (value % step);
}

bool supportedEntryFields(uint16_t flags, uint16_t method, uint16_t version) {
    if (flags & (1U | 0x40U | 0x2000U)) return false;
    if (method != 0 && method != 8) return false;
    if (flags & ~0x080eU) return false;
    if (method == 0 && (flags & 6U)) return false;
    if (version > 45) return false;
    if (version < (method == 8 ? 20 : 10)) return false;
    return true;
}

bool parseZip64Extra(const std::vector<uint8_t>& bytes, bool needUnpacked, bool needPacked,
                     bool needOffset, bool needDisk, uint64_t& unpacked, uint64_t& packed,
                     uint64_t& offset, uint32_t& disk, bool& hasZip64) {
    hasZip64 = false;
    size_t position = 0;
    while (position < bytes.size()) {
        if (bytes.size() - position < 4) return false;
        const uint16_t id = le16(bytes.data() + position);
        const size_t length = le16(bytes.data() + position + 2);
        position += 4;
        if (length > bytes.size() - position) return false;
        if (id == 1) {
            if (hasZip64) return false;
            hasZip64 = true;
            size_t within = 0;
            auto take64 = [&](bool needed, uint64_t& value) {
                if (!needed) return true;
                if (length - within < 8) return false;
                value = le64(bytes.data() + position + within);
                within += 8;
                return true;
            };
            if (!take64(needUnpacked, unpacked) || !take64(needPacked, packed) ||
                !take64(needOffset, offset)) return false;
            if (needDisk) {
                if (length - within < 4) return false;
                disk = le32(bytes.data() + position + within);
            }
        }
        position += length;
    }
    if ((needUnpacked || needPacked || needOffset || needDisk) && !hasZip64) return false;
    return true;
}

// zlib stores a back-pointer (state->strm) to the z_stream address, so the
// z_stream object must remain address-stable across moves.
class InflateState {
public:
    InflateState() = default;
    ~InflateState() { reset(); }
    InflateState(const InflateState&) = delete;
    InflateState& operator=(const InflateState&) = delete;
    InflateState(InflateState&& other) noexcept
        : stream_(std::move(other.stream_)), active_(other.active_) {
        other.active_ = false;
    }
    InflateState& operator=(InflateState&& other) noexcept {
        if (this != &other) {
            reset();
            stream_ = std::move(other.stream_);
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }

    bool init() {
        reset();
        auto s = std::make_unique<z_stream>();
        *s = {};
        if (inflateInit2(s.get(), -MAX_WBITS) != Z_OK) return false;
        stream_ = std::move(s);
        active_ = true;
        return true;
    }

    bool copyFrom(const InflateState& source) {
        reset();
        if (!source.active_ || !source.stream_) return false;
        auto s = std::make_unique<z_stream>();
        *s = {};
        if (inflateCopy(s.get(), source.stream_.get()) != Z_OK) return false;
        stream_ = std::move(s);
        active_ = true;
        return true;
    }

    void reset() {
        if (active_ && stream_) {
            inflateEnd(stream_.get());
        }
        active_ = false;
        stream_.reset();
    }

    z_stream& raw() { return *stream_; }
    bool active() const { return active_; }

private:
    std::unique_ptr<z_stream> stream_;
    bool active_ = false;
};

int feedDeflate(InflateState& state, const uint8_t* data, size_t size,
                uint64_t& consumed, uint64_t& produced, uLong& crc,
                uint64_t maxUnpacked, std::array<uint8_t, ioBlockSize>& output) {
    if (size == 0) return Z_OK;
    auto& s = state.raw();
    s.next_in = const_cast<Bytef*>(data);
    s.avail_in = static_cast<uInt>(size);
    int status = Z_OK;
    bool ran = false;
    while (s.avail_in > 0 || !ran || s.avail_out == 0) {
        ran = true;
        s.next_out = output.data();
        s.avail_out = static_cast<uInt>(output.size());
        const uInt beforeIn = s.avail_in;
        status = inflate(&s, Z_NO_FLUSH);
        const uInt used = beforeIn - s.avail_in;
        const size_t out = output.size() - s.avail_out;
        consumed += used;
        if (out > 0) {
            if (out > maxUnpacked - produced) {
                s.next_in = Z_NULL;
                s.avail_in = 0;
                return Z_DATA_ERROR;
            }
            crc = crc32(crc, output.data(), static_cast<uInt>(out));
            produced += out;
        }
        if (status == Z_STREAM_END) break;
        if (status == Z_BUF_ERROR && s.avail_in == 0) {
            status = Z_OK;
            break;
        }
        if (status != Z_OK) {
            s.next_in = Z_NULL;
            s.avail_in = 0;
            return status;
        }
        if (s.avail_in == 0 && s.avail_out > 0) break;
    }
    s.next_in = Z_NULL;
    s.avail_in = 0;
    return status;
}

struct CandidateBudget {
    const ReassemblyLimits& limits;
    WorkBudget* globalBudget = nullptr;
    WorkBudget::Clock::time_point started{};
    uint64_t probes = 0;
    uint64_t rereadBytes = 0;
    std::string stopReason;
    std::string ioError;

    CandidateBudget(const ReassemblyLimits& l, WorkBudget* g)
        : limits(l), globalBudget(g),
          started(g ? g->now() : WorkBudget::Clock::now()) {}

    bool check() {
        if (!stopReason.empty() || !ioError.empty()) return false;
        if (globalBudget && !globalBudget->check()) {
            stopReason = toString(globalBudget->stopReason());
            return false;
        }
        if (limits.timeLimitPerCandidate.count() > 0) {
            const auto now = globalBudget ? globalBudget->now() : WorkBudget::Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - started) >=
                limits.timeLimitPerCandidate) {
                stopReason = "reassembly_candidate_time_limit";
                return false;
            }
        }
        return true;
    }

    bool claimProbe() {
        if (!check()) return false;
        if (probes >= limits.maximumSplitProbesPerCandidate) {
            stopReason = "reassembly_probe_limit";
            return false;
        }
        ++probes;
        return true;
    }

    bool readExact(const ImageReader& image, uint64_t offset, void* destination, size_t size) {
        if (!check()) return false;
        if (size == 0) return true;
        if (offset > image.size() || size > image.size() - offset) return false;
        if (size > limits.maximumRereadBytesPerCandidate - rereadBytes) {
            stopReason = "reassembly_reread_limit";
            return false;
        }
        std::string error;
        if (!image.readExact(offset, destination, size, error)) {
            if (globalBudget && !globalBudget->check()) {
                stopReason = toString(globalBudget->stopReason());
            } else {
                ioError = error;
            }
            return false;
        }
        rereadBytes += size;
        return true;
    }

    bool isCandidateLimit() const {
        return stopReason == "reassembly_probe_limit" ||
               stopReason == "reassembly_reread_limit" ||
               stopReason == "reassembly_candidate_time_limit" ||
               stopReason.rfind("zip_", 0) == 0;
    }
};

struct CdEntry {
    uint64_t localOffset = 0;
    uint64_t packed = 0;
    uint64_t unpacked = 0;
    uint32_t crc = 0;
    uint32_t timestamp = 0;
    uint16_t version = 0;
    uint16_t flags = 0;
    uint16_t method = 0;
    bool zip64 = false;
    std::vector<uint8_t> name;
};

struct ParsedEnd {
    uint64_t physicalEndOffset = 0;
    uint64_t cdOffset = 0;
    uint64_t cdSize = 0;
    uint64_t entryCount = 0;
    uint64_t eocdOffset = 0;
    uint64_t totalLength = 0;
    uint64_t zip64Offset = 0;
    bool isZip64 = false;
    bool cdInFragment2 = false;
    bool hasForcedP1 = false;
    uint64_t forcedP1 = 0;
    std::vector<CdEntry> entries;
};

struct LocalKey {
    uint16_t method = 0;
    uint16_t flags = 0;
    uint32_t timestamp = 0;
    uint16_t nameLen = 0;

    bool operator==(const LocalKey& other) const {
        return method == other.method && flags == other.flags &&
               timestamp == other.timestamp && nameLen == other.nameLen;
    }
};

struct LocalKeyHash {
    size_t operator()(const LocalKey& key) const {
        uint64_t value = (static_cast<uint64_t>(key.method) << 48) |
                         (static_cast<uint64_t>(key.flags) << 32) |
                         static_cast<uint64_t>(key.timestamp);
        value ^= static_cast<uint64_t>(key.nameLen) * 0x9e3779b97f4a7c15ULL;
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33;
        return static_cast<size_t>(value);
    }
};

struct LocalHead {
    uint64_t physicalOffset = 0;
    uint16_t version = 0;
    uint16_t flags = 0;
    uint16_t method = 0;
    uint32_t timestamp = 0;
    uint32_t crc32 = 0;
    uint32_t packed32 = 0;
    uint32_t unpacked32 = 0;
    uint16_t nameLen = 0;
    uint16_t extraLen = 0;
    std::vector<uint8_t> namePrefix; // up to min(nameLen, sectorSize - 30) bytes
};

bool localMatchesCdMeta(uint16_t localVersion, uint16_t localFlags, uint16_t localMethod,
                        uint32_t localTimestamp, uint32_t localCrc, uint64_t localPacked,
                        uint64_t localUnpacked, bool localZip64, const CdEntry& cd) {
    if (localFlags != cd.flags || localMethod != cd.method || localTimestamp != cd.timestamp) return false;
    const bool versionAgrees = localVersion == cd.version ||
                               (cd.zip64 && cd.version == 45 && localVersion < 45);
    if (!versionAgrees) return false;
    if (localZip64 && localVersion < 45) return false;
    if (localFlags & 8U) {
        if (localCrc != 0 && localCrc != cd.crc) return false;
        if (localPacked != 0 && localPacked != cd.packed) return false;
        if (localUnpacked != 0 && localUnpacked != cd.unpacked) return false;
    } else {
        if (localCrc != cd.crc || localPacked != cd.packed || localUnpacked != cd.unpacked) return false;
    }
    return true;
}

bool readAndMatchLocalHeader(const ImageReader& image, uint64_t physicalOffset,
                             const CdEntry& cd, uint64_t& headerSize,
                             CandidateBudget& cb) {
    if (physicalOffset > image.size() || image.size() - physicalOffset < 30) return false;
    std::array<uint8_t, 30> hdr{};
    if (!cb.readExact(image, physicalOffset, hdr.data(), hdr.size())) return false;
    if (le32(hdr.data()) != localSignature) return false;
    const uint16_t version = le16(hdr.data() + 4);
    const uint16_t flags = le16(hdr.data() + 6);
    const uint16_t method = le16(hdr.data() + 8);
    const uint32_t timestamp = le32(hdr.data() + 10);
    const uint32_t crc = le32(hdr.data() + 14);
    uint64_t packed = le32(hdr.data() + 18);
    uint64_t unpacked = le32(hdr.data() + 22);
    const size_t nameSize = le16(hdr.data() + 26);
    const size_t extraSize = le16(hdr.data() + 28);
    if (!supportedEntryFields(flags, method, version)) return false;
    if (nameSize != cd.name.size()) return false;
    headerSize = 30ULL + nameSize + extraSize;
    if (physicalOffset > image.size() || headerSize > image.size() - physicalOffset) return false;
    std::vector<uint8_t> name(nameSize), extra(extraSize);
    if (nameSize > 0 && !cb.readExact(image, physicalOffset + 30, name.data(), nameSize)) return false;
    if (name != cd.name) return false;
    if (extraSize > 0 && !cb.readExact(image, physicalOffset + 30 + nameSize, extra.data(), extraSize)) return false;
    uint64_t unusedOffset = 0;
    uint32_t unusedDisk = 0;
    bool hasZip64 = false;
    if (!parseZip64Extra(extra, unpacked == sentinel32, packed == sentinel32, false, false,
                         unpacked, packed, unusedOffset, unusedDisk, hasZip64)) return false;
    return localMatchesCdMeta(version, flags, method, timestamp, crc, packed, unpacked, hasZip64, cd);
}

bool readAndMatchSplitLocalHeader(const ImageReader& image, uint64_t p1, uint64_t p2, uint64_t k,
                                  uint64_t totalLength, const CdEntry& cd, uint64_t& headerSize,
                                  CandidateBudget& cb) {
    RecoveryCandidate temp;
    temp.startOffset = p1;
    temp.logicalSize = totalLength;
    temp.extents = {{p1, k, false}, {p2, totalLength - k, false}};
    CandidateReader reader(image, temp, cb.globalBudget);
    if (!reader.valid()) return false;
    if (cd.localOffset > reader.size() || reader.size() - cd.localOffset < 30) return false;
    std::array<uint8_t, 30> hdr{};
    std::string error;
    if (!cb.check()) return false;
    if (30 > cb.limits.maximumRereadBytesPerCandidate - cb.rereadBytes) {
        cb.stopReason = "reassembly_reread_limit";
        return false;
    }
    if (!reader.readExact(cd.localOffset, hdr.data(), hdr.size(), error)) return false;
    cb.rereadBytes += hdr.size();
    if (le32(hdr.data()) != localSignature) return false;
    const uint16_t version = le16(hdr.data() + 4);
    const uint16_t flags = le16(hdr.data() + 6);
    const uint16_t method = le16(hdr.data() + 8);
    const uint32_t timestamp = le32(hdr.data() + 10);
    const uint32_t crc = le32(hdr.data() + 14);
    uint64_t packed = le32(hdr.data() + 18);
    uint64_t unpacked = le32(hdr.data() + 22);
    const size_t nameSize = le16(hdr.data() + 26);
    const size_t extraSize = le16(hdr.data() + 28);
    if (!supportedEntryFields(flags, method, version)) return false;
    if (nameSize != cd.name.size()) return false;
    headerSize = 30ULL + nameSize + extraSize;
    if (headerSize > reader.size() - cd.localOffset) return false;
    if (nameSize + extraSize > cb.limits.maximumRereadBytesPerCandidate - cb.rereadBytes) {
        cb.stopReason = "reassembly_reread_limit";
        return false;
    }
    std::vector<uint8_t> name(nameSize), extra(extraSize);
    if (nameSize > 0 && !reader.readExact(cd.localOffset + 30, name.data(), nameSize, error)) return false;
    cb.rereadBytes += nameSize;
    if (name != cd.name) return false;
    if (extraSize > 0 && !reader.readExact(cd.localOffset + 30 + nameSize, extra.data(), extraSize, error)) return false;
    cb.rereadBytes += extraSize;
    uint64_t unusedOffset = 0;
    uint32_t unusedDisk = 0;
    bool hasZip64 = false;
    if (!parseZip64Extra(extra, unpacked == sentinel32, packed == sentinel32, false, false,
                         unpacked, packed, unusedOffset, unusedDisk, hasZip64)) return false;
    return localMatchesCdMeta(version, flags, method, timestamp, crc, packed, unpacked, hasZip64, cd);
}

bool parseCentralDirectory(const ImageReader& image, uint64_t cdPhysicalStart, uint64_t cdSize,
                           uint64_t cdLogicalStart, uint64_t expectedEntries,
                           const ZipLimits& zipLimits, WorkBudget* budget,
                           std::vector<CdEntry>& entries) {
    entries.clear();
    if (expectedEntries == 0 || expectedEntries > zipLimits.maximumEntries) return false;
    if (cdSize > zipLimits.maximumDirectorySize) return false;
    if (cdSize / 46 < expectedEntries) return false;
    if (cdPhysicalStart > image.size() || cdSize > image.size() - cdPhysicalStart) return false;

    std::vector<uint8_t> buffer(static_cast<size_t>(cdSize));
    std::string error;
    if (budget && !budget->check()) return false;
    if (!image.readExact(cdPhysicalStart, buffer.data(), buffer.size(), error)) return false;

    size_t pos = 0;
    uint64_t totalUnpacked = 0;
    entries.reserve(static_cast<size_t>(expectedEntries));
    for (uint64_t i = 0; i < expectedEntries; ++i) {
        if (budget && (i % 1024 == 0) && !budget->check()) return false;
        if (buffer.size() - pos < 46) return false;
        const uint8_t* hdr = buffer.data() + pos;
        if (le32(hdr) != centralSignature) return false;
        const uint16_t version = le16(hdr + 6);
        const uint16_t flags = le16(hdr + 8);
        const uint16_t method = le16(hdr + 10);
        if (!supportedEntryFields(flags, method, version)) return false;
        const size_t nameSize = le16(hdr + 28);
        const size_t extraSize = le16(hdr + 30);
        const size_t commentSize = le16(hdr + 32);
        const size_t recordSize = 46 + nameSize + extraSize + commentSize;
        if (recordSize > buffer.size() - pos) return false;

        CdEntry entry;
        entry.version = version;
        entry.flags = flags;
        entry.method = method;
        entry.timestamp = le32(hdr + 12);
        entry.crc = le32(hdr + 16);
        entry.packed = le32(hdr + 20);
        entry.unpacked = le32(hdr + 24);
        entry.localOffset = le32(hdr + 42);
        uint32_t disk = le16(hdr + 34);
        entry.name.assign(buffer.begin() + static_cast<std::ptrdiff_t>(pos + 46),
                          buffer.begin() + static_cast<std::ptrdiff_t>(pos + 46 + nameSize));
        std::vector<uint8_t> extra(buffer.begin() + static_cast<std::ptrdiff_t>(pos + 46 + nameSize),
                                   buffer.begin() + static_cast<std::ptrdiff_t>(pos + 46 + nameSize + extraSize));
        if (!parseZip64Extra(extra, entry.unpacked == sentinel32, entry.packed == sentinel32,
                             entry.localOffset == sentinel32, disk == 0xffff,
                             entry.unpacked, entry.packed, entry.localOffset, disk, entry.zip64)) return false;
        if (disk != 0) return false;
        if (entry.zip64 && entry.version < 45) return false;
        if (entry.method == 0 && entry.packed != entry.unpacked) return false;
        if (entry.unpacked > zipLimits.maximumUncompressedSize - totalUnpacked) return false;
        totalUnpacked += entry.unpacked;
        entries.push_back(std::move(entry));
        pos += recordSize;
    }
    if (pos != buffer.size()) return false;

    std::sort(entries.begin(), entries.end(), [](const CdEntry& a, const CdEntry& b) {
        return a.localOffset < b.localOffset;
    });
    if (entries[0].localOffset != 0) return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        const uint64_t nextOffset = (i + 1 < entries.size()) ? entries[i + 1].localOffset : cdLogicalStart;
        if (entries[i].localOffset >= nextOffset) return false;
        uint64_t minEnd = 0;
        if (!addSafe(entries[i].localOffset, 30ULL + entries[i].name.size(), minEnd) ||
            !addSafe(minEnd, entries[i].packed, minEnd) || minEnd > nextOffset) return false;
    }
    return true;
}

bool parseZip64EndAt(const ImageReader& image, uint64_t zip64PhysicalOffset,
                     const ZipLimits& zipLimits, uint64_t& recordSize,
                     uint64_t& cdOffset, uint64_t& cdSize, uint64_t& entryCount) {
    if (zip64PhysicalOffset > image.size() || image.size() - zip64PhysicalOffset < 56) return false;
    std::array<uint8_t, 56> z64{};
    std::string error;
    if (!image.readExact(zip64PhysicalOffset, z64.data(), z64.size(), error)) return false;
    if (le32(z64.data()) != zip64Signature) return false;
    recordSize = le64(z64.data() + 4);
    if (recordSize < 44 || recordSize > zipLimits.maximumDirectorySize) return false;
    const uint16_t versionNeeded = le16(z64.data() + 14);
    if (versionNeeded != 45) return false;
    if (le32(z64.data() + 16) != 0 || le32(z64.data() + 20) != 0) return false;
    const uint64_t diskCount = le64(z64.data() + 24);
    const uint64_t totalCount = le64(z64.data() + 32);
    if (diskCount != totalCount) return false;
    entryCount = totalCount;
    cdSize = le64(z64.data() + 40);
    cdOffset = le64(z64.data() + 48);
    return true;
}

std::vector<ParsedEnd> parseEnds(const ImageReader& image, const ZipAnchorIndex& anchors,
                                 const PhysicalCoverage& existingCoverage, const ZipLimits& zipLimits,
                                 WorkBudget* budget) {
    std::vector<ParsedEnd> result;
    for (uint64_t pE : anchors.ends) {
        if (budget && !budget->check()) break;
        if (pE > image.size() || image.size() - pE < 22) continue;
        if (existingCoverage.overlaps({{pE, 22, false}})) continue;
        std::array<uint8_t, 22> eocd{};
        std::string error;
        if (!image.readExact(pE, eocd.data(), eocd.size(), error)) continue;
        if (le32(eocd.data()) != endSignature) continue;
        const uint16_t disk = le16(eocd.data() + 4);
        const uint16_t cdDisk = le16(eocd.data() + 6);
        const uint16_t diskCount = le16(eocd.data() + 8);
        const uint16_t totalCount = le16(eocd.data() + 10);
        const uint32_t cdSize32 = le32(eocd.data() + 12);
        const uint32_t cdOffset32 = le32(eocd.data() + 16);
        const uint16_t commentLen = le16(eocd.data() + 20);
        if (22ULL + commentLen > image.size() - pE) continue;
        if ((disk != 0 && disk != 0xffff) || (cdDisk != 0 && cdDisk != 0xffff)) continue;

        auto agrees = [](uint64_t field, uint64_t sentinel, uint64_t expected) {
            return field == sentinel || field == expected;
        };

        bool parsedZip64 = false;
        if (pE >= 20) {
            std::array<uint8_t, 20> loc{};
            if (image.readExact(pE - 20, loc.data(), loc.size(), error) &&
                le32(loc.data()) == locatorSignature &&
                le32(loc.data() + 4) == 0 && le32(loc.data() + 16) == 1) {
                const uint64_t z64LogicalOffset = le64(loc.data() + 8);
                uint64_t pZ = 0;
                uint64_t recordSize = 0, cdOff = 0, cdSz = 0, count = 0;
                bool foundZ64 = false;
                if (pE >= 76 && parseZip64EndAt(image, pE - 76, zipLimits, recordSize, cdOff, cdSz, count) &&
                    recordSize == 44) {
                    pZ = pE - 76;
                    foundZ64 = true;
                } else {
                    auto it = std::lower_bound(anchors.zip64Ends.begin(), anchors.zip64Ends.end(), pE - 20);
                    while (it != anchors.zip64Ends.begin()) {
                        --it;
                        const uint64_t dist = (pE - 20) - *it;
                        if (dist > 12ULL + zipLimits.maximumDirectorySize) break;
                        if (dist < 56) continue;
                        if (parseZip64EndAt(image, *it, zipLimits, recordSize, cdOff, cdSz, count) &&
                            12ULL + recordSize == dist) {
                            pZ = *it;
                            foundZ64 = true;
                            break;
                        }
                    }
                }
                (void)pZ;
                if (foundZ64) {
                    uint64_t cdEnd = 0, eocdLogical = 0, totalLen = 0;
                    if (addSafe(cdOff, cdSz, cdEnd) && cdEnd == z64LogicalOffset &&
                        addSafe(z64LogicalOffset, 12ULL + recordSize + 20ULL, eocdLogical) &&
                        addSafe(eocdLogical, 22ULL + commentLen, totalLen) &&
                        count > 0 && count <= zipLimits.maximumEntries &&
                        cdSz <= zipLimits.maximumDirectorySize &&
                        totalLen <= zipLimits.maximumArchiveSize &&
                        totalLen <= image.size() &&
                        agrees(diskCount, 0xffff, count) && agrees(totalCount, 0xffff, count) &&
                        agrees(cdSize32, sentinel32, cdSz) && agrees(cdOffset32, sentinel32, cdOff)) {
                        ParsedEnd item;
                        item.physicalEndOffset = pE;
                        item.cdOffset = cdOff;
                        item.cdSize = cdSz;
                        item.entryCount = count;
                        item.eocdOffset = eocdLogical;
                        item.totalLength = totalLen;
                        item.zip64Offset = z64LogicalOffset;
                        item.isZip64 = true;
                        const uint64_t delta = eocdLogical - cdOff;
                        if (pE >= delta) {
                            item.cdInFragment2 = parseCentralDirectory(
                                image, pE - delta, cdSz, cdOff, count, zipLimits, budget, item.entries);
                        }
                        result.push_back(std::move(item));
                        parsedZip64 = true;
                    }
                }
            }
        }
        if (parsedZip64) continue;

        const bool hasSentinel = disk == 0xffff || cdDisk == 0xffff || diskCount == 0xffff ||
                                 totalCount == 0xffff || cdSize32 == sentinel32 || cdOffset32 == sentinel32;
        if (hasSentinel) {
            // Handle split occurring between ZIP64 EOCD (in Fragment 1) and EOCD (in Fragment 2).
            for (uint64_t pZ : anchors.zip64Ends) {
                if (budget && !budget->check()) break;
                if (existingCoverage.overlaps({{pZ, 56, false}})) continue;
                uint64_t recordSize = 0, cdOff = 0, cdSz = 0, count = 0;
                if (!parseZip64EndAt(image, pZ, zipLimits, recordSize, cdOff, cdSz, count)) continue;
                uint64_t z64Logical = 0, eocdLogical = 0, totalLen = 0;
                if (!addSafe(cdOff, cdSz, z64Logical) || pZ < z64Logical) continue;
                if (!addSafe(z64Logical, 12ULL + recordSize + 20ULL, eocdLogical) ||
                    !addSafe(eocdLogical, 22ULL + commentLen, totalLen)) continue;
                if (count == 0 || count > zipLimits.maximumEntries ||
                    cdSz > zipLimits.maximumDirectorySize ||
                    totalLen > zipLimits.maximumArchiveSize || totalLen > image.size()) continue;
                if (!agrees(diskCount, 0xffff, count) || !agrees(totalCount, 0xffff, count) ||
                    !agrees(cdSize32, sentinel32, cdSz) || !agrees(cdOffset32, sentinel32, cdOff)) continue;
                const uint64_t p1 = pZ - z64Logical;
                if (!std::binary_search(anchors.locals.begin(), anchors.locals.end(), p1)) continue;
                ParsedEnd item;
                item.physicalEndOffset = pE;
                item.cdOffset = cdOff;
                item.cdSize = cdSz;
                item.entryCount = count;
                item.eocdOffset = eocdLogical;
                item.totalLength = totalLen;
                item.zip64Offset = z64Logical;
                item.isZip64 = true;
                item.cdInFragment2 = false;
                item.hasForcedP1 = true;
                item.forcedP1 = p1;
                result.push_back(std::move(item));
            }
            continue;
        }

        if (disk != 0 || cdDisk != 0 || diskCount != totalCount || totalCount == 0) continue;
        uint64_t eocdLogical = 0, totalLen = 0;
        if (!addSafe(cdOffset32, cdSize32, eocdLogical) ||
            !addSafe(eocdLogical, 22ULL + commentLen, totalLen)) continue;
        if (totalCount > zipLimits.maximumEntries || cdSize32 > zipLimits.maximumDirectorySize ||
            totalLen > zipLimits.maximumArchiveSize || totalLen > image.size() ||
            cdSize32 / 46 < totalCount) continue;

        ParsedEnd item;
        item.physicalEndOffset = pE;
        item.cdOffset = cdOffset32;
        item.cdSize = cdSize32;
        item.entryCount = totalCount;
        item.eocdOffset = eocdLogical;
        item.totalLength = totalLen;
        if (pE >= cdSize32) {
            item.cdInFragment2 = parseCentralDirectory(
                image, pE - cdSize32, cdSize32, cdOffset32, totalCount, zipLimits, budget, item.entries);
        }
        result.push_back(std::move(item));
    }
    return result;
}

bool nonOverlappingFragments(uint64_t p1, const ParsedEnd& end, uint64_t imageSize) {
    if (p1 >= imageSize) return false;
    const uint64_t pEndTail = end.physicalEndOffset + (end.totalLength - end.eocdOffset);
    const bool forward = end.physicalEndOffset > p1 && (end.physicalEndOffset - p1) > end.eocdOffset;
    const bool reverse = pEndTail <= p1;
    return forward || reverse;
}

bool computeValidSplitBounds(uint64_t p1, const ParsedEnd& end, uint64_t imageSize,
                             uint64_t& kMin, uint64_t& kMax) {
    kMin = 1;
    if (end.eocdOffset > end.physicalEndOffset) {
        kMin = std::max(kMin, end.eocdOffset - end.physicalEndOffset);
    }
    const uint64_t maxFromP1 = imageSize - p1;
    kMax = std::min(end.totalLength - 1, maxFromP1);
    return kMin <= kMax;
}

bool validateCandidateSplit(const ImageReader& image, const FormatCarver* zipCarver,
                            uint64_t p1, const ParsedEnd& end, uint64_t splitPoint,
                            CandidateBudget& cb, ReassembledCandidate& out) {
    if (splitPoint == 0 || splitPoint >= end.totalLength) return false;
    if (splitPoint > image.size() - p1) return false;
    if (end.eocdOffset < splitPoint) return false;
    const uint64_t delta = end.eocdOffset - splitPoint;
    if (end.physicalEndOffset < delta) return false;
    const uint64_t p2 = end.physicalEndOffset - delta;
    const uint64_t secondLen = end.totalLength - splitPoint;
    if (p2 > image.size() || secondLen > image.size() - p2) return false;
    // Double-check physical non-overlap.
    if (p1 < p2 + secondLen && p2 < p1 + splitPoint) return false;

    RecoveryCandidate cand;
    cand.formatId = "zip";
    cand.startOffset = p1;
    cand.logicalSize = end.totalLength;
    cand.extents = {{p1, splitPoint, false}, {p2, secondLen, false}};
    cand.method = RecoveryMethod::RawReassembled;
    cand.evidence.push_back({"header_signature", 20, "zip.local"});
    cand.evidence.push_back(
        {"two_fragment_reassembly", 0,
         "split=" + std::to_string(splitPoint) + ", probes=" + std::to_string(cb.probes) +
         ", reread_bytes=" + std::to_string(cb.rereadBytes)});
    ValidationResult validation = zipCarver->validate(image, cand, cb.globalBudget);
    if (validation.stopReason == "io_error") {
        cb.ioError = validation.diagnostics.empty() ? "input read failed" : validation.diagnostics.back();
        return false;
    }
    if (!validation.stopReason.empty()) {
        cb.stopReason = validation.stopReason;
        return false;
    }
    if (validation.state != ValidationState::Valid || validation.validatedLength != end.totalLength) {
        return false;
    }
    out.candidate = std::move(cand);
    out.validation = std::move(validation);
    return true;
}

// Fast linear-time Store split finder using forward prefix CRCs and backward crc32_combine.
bool searchStoreSplit(const ImageReader& image, const FormatCarver* zipCarver,
                      uint64_t p1, const ParsedEnd& end, const CdEntry& entry,
                      uint64_t dataStart, uint64_t payloadMin, uint64_t payloadMax,
                      CandidateBudget& cb, ReassembledCandidate& out) {
    const uint64_t step = cb.limits.sectorSize;
    const uint64_t dataEnd = dataStart + entry.packed;
    if (payloadMin > payloadMax || payloadMin < dataStart || payloadMax > dataEnd) return false;

    auto readFrag1Crc = [&](uint64_t logicalFrom, uint64_t logicalTo, uLong& crc) -> bool {
        std::array<uint8_t, ioBlockSize> buf{};
        uint64_t pos = logicalFrom;
        while (pos < logicalTo) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), logicalTo - pos));
            if (!cb.readExact(image, p1 + pos, buf.data(), chunk)) return false;
            crc = crc32(crc, buf.data(), static_cast<uInt>(chunk));
            pos += chunk;
        }
        return true;
    };

    auto phys2 = [&](uint64_t logical) -> uint64_t {
        return end.physicalEndOffset - (end.eocdOffset - logical);
    };

    auto readFrag2Crc = [&](uint64_t logicalFrom, uint64_t logicalTo, uLong& crc) -> bool {
        std::array<uint8_t, ioBlockSize> buf{};
        uint64_t pos = logicalFrom;
        while (pos < logicalTo) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), logicalTo - pos));
            if (!cb.readExact(image, phys2(pos), buf.data(), chunk)) return false;
            crc = crc32(crc, buf.data(), static_cast<uInt>(chunk));
            pos += chunk;
        }
        return true;
    };

    const uint64_t totalSectors = (payloadMax - payloadMin) / step;
    // Compute initial prefix CRC for [dataStart, payloadMin)
    uLong basePrefixCrc = crc32(0, Z_NULL, 0);
    if (!readFrag1Crc(dataStart, payloadMin, basePrefixCrc)) return false;

    // Precompute suffix CRC for [payloadMax, dataEnd)
    uLong runningSuffixCrc = crc32(0, Z_NULL, 0);
    if (!readFrag2Crc(payloadMax, dataEnd, runningSuffixCrc)) return false;
    uint64_t runningSuffixLen = dataEnd - payloadMax;

    // Precompute prefix CRCs at window boundaries if totalSectors > maxStoreWindowSectors.
    const uint64_t numWindows = (totalSectors / maxStoreWindowSectors) + 1;
    std::vector<uLong> windowStartCrc(static_cast<size_t>(numWindows), 0);
    windowStartCrc[0] = basePrefixCrc;
    if (numWindows > 1) {
        uLong cur = basePrefixCrc;
        for (uint64_t w = 0; w + 1 < numWindows; ++w) {
            const uint64_t from = payloadMin + w * maxStoreWindowSectors * step;
            const uint64_t to = payloadMin + (w + 1) * maxStoreWindowSectors * step;
            if (!readFrag1Crc(from, to, cur)) return false;
            windowStartCrc[static_cast<size_t>(w + 1)] = cur;
        }
    }

    // Process windows from the last window backwards so suffix CRC advances once linearly.
    std::vector<uint32_t> prefixCrcs;
    std::vector<uint8_t> blockBuf(ioBlockSize);
    for (uint64_t w = numWindows; w-- > 0;) {
        const uint64_t secStart = w * maxStoreWindowSectors;
        const uint64_t secEnd = std::min(totalSectors, (w + 1) * maxStoreWindowSectors);
        const uint64_t count = secEnd - secStart;
        prefixCrcs.resize(static_cast<size_t>(count + 1));
        uLong crc = windowStartCrc[static_cast<size_t>(w)];
        prefixCrcs[0] = static_cast<uint32_t>(crc);

        // Fill prefix CRCs for this window in 64 KiB reads.
        uint64_t s = 0;
        while (s < count) {
            const uint64_t batchSectors = std::min<uint64_t>(count - s, std::max<uint64_t>(1, ioBlockSize / step));
            const size_t bytes = static_cast<size_t>(batchSectors * step);
            if (bytes > blockBuf.size()) blockBuf.resize(bytes);
            const uint64_t logicalPos = payloadMin + (secStart + s) * step;
            if (!cb.readExact(image, p1 + logicalPos, blockBuf.data(), bytes)) return false;
            for (uint64_t b = 0; b < batchSectors; ++b) {
                crc = crc32(crc, blockBuf.data() + static_cast<size_t>(b * step), static_cast<uInt>(step));
                prefixCrcs[static_cast<size_t>(s + b + 1)] = static_cast<uint32_t>(crc);
            }
            s += batchSectors;
        }

        // Test secEnd down to secStart backwards while updating runningSuffixCrc in buffered reverse reads.
        const uint64_t startCheck = (w + 1 == numWindows) ? count : (count - 1);
        uint64_t bufStartSec = secEnd; // [bufStartSec, bufEndSec) currently loaded in blockBuf
        uint64_t bufEndSec = secEnd;
        for (uint64_t idx = startCheck + 1; idx-- > 0;) {
            if (idx < count && (secStart + idx) < secEnd) {
                // Step suffix from (secStart + idx + 1) back to (secStart + idx)
                const uint64_t targetSec = secStart + idx;
                if (targetSec < bufStartSec) {
                    const uint64_t batchSectors = std::min<uint64_t>(
                        targetSec - secStart + 1, std::max<uint64_t>(1, ioBlockSize / step));
                    bufEndSec = targetSec + 1;
                    bufStartSec = bufEndSec - batchSectors;
                    const size_t bytes = static_cast<size_t>(batchSectors * step);
                    if (bytes > blockBuf.size()) blockBuf.resize(bytes);
                    const uint64_t logicalPos = payloadMin + bufStartSec * step;
                    if (!cb.readExact(image, phys2(logicalPos), blockBuf.data(), bytes)) return false;
                }
                const uint8_t* secPtr = blockBuf.data() + static_cast<size_t>((targetSec - bufStartSec) * step);
                const uLong secCrc = crc32(0, secPtr, static_cast<uInt>(step));
                runningSuffixCrc = crc32_combine(secCrc, runningSuffixCrc, static_cast<z_off_t>(runningSuffixLen));
                runningSuffixLen += step;
            }
            const uLong combined = crc32_combine(
                prefixCrcs[static_cast<size_t>(idx)], runningSuffixCrc, static_cast<z_off_t>(runningSuffixLen));
            if (static_cast<uint32_t>(combined) == entry.crc) {
                if (!cb.claimProbe()) return false;
                const uint64_t k = payloadMin + (secStart + idx) * step;
                if (validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) return true;
            }
        }
    }
    return false;
}

// Deflate split finder: forward scan to k_fail with bounded inflateCopy checkpoints,
// then backwards search from k_fail with 4 KiB fast-reject suffix probes.
bool searchDeflateSplit(const ImageReader& image, const FormatCarver* zipCarver,
                        uint64_t p1, const ParsedEnd& end, const CdEntry& entry,
                        uint64_t dataStart, uint64_t payloadMin, uint64_t payloadMax,
                        CandidateBudget& cb, ReassembledCandidate& out) {
    const uint64_t step = cb.limits.sectorSize;
    const uint64_t dataEnd = dataStart + entry.packed;
    if (payloadMin > payloadMax || payloadMin < dataStart || payloadMax > dataEnd) return false;

    auto phys2 = [&](uint64_t logical) -> uint64_t {
        return end.physicalEndOffset - (end.eocdOffset - logical);
    };

    struct Checkpoint {
        uint64_t k = 0;
        uint64_t consumed = 0;
        uint64_t produced = 0;
        uLong crc = 0;
        InflateState state;
    };

    std::array<uint8_t, ioBlockSize> outBuf{};
    std::vector<uint8_t> inBuf(ioBlockSize);
    std::vector<uint8_t> probeBuf(ioBlockSize);

    InflateState prefix;
    if (!prefix.init()) return false;
    uint64_t consumed = 0;
    uint64_t produced = 0;
    uLong crc = crc32(0, Z_NULL, 0);

    // Inflate Fragment 1 prefix [dataStart, payloadMin).
    {
        uint64_t pos = dataStart;
        while (pos < payloadMin) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(inBuf.size(), payloadMin - pos));
            if (!cb.readExact(image, p1 + pos, inBuf.data(), chunk)) return false;
            const int status = feedDeflate(prefix, inBuf.data(), chunk, consumed, produced, crc,
                                           entry.unpacked, outBuf);
            if (status == Z_STREAM_END) {
                if (consumed == entry.packed && produced == entry.unpacked &&
                    static_cast<uint32_t>(crc) == entry.crc) {
                    return false; // Entire deflate stream already completed before payloadMin
                }
                return false; // Premature end before payloadMin
            }
            if (status != Z_OK) return false;
            pos += chunk;
        }
    }

    const uint64_t maxCp = std::max<uint64_t>(2, cb.limits.maximumCheckpoints);
    std::vector<Checkpoint> checkpoints;
    auto saveCheckpoint = [&](std::vector<Checkpoint>& list, uint64_t k,
                              uint64_t c, uint64_t p, uLong r, const InflateState& st) -> bool {
        Checkpoint cp;
        cp.k = k;
        cp.consumed = c;
        cp.produced = p;
        cp.crc = r;
        if (!cp.state.copyFrom(st)) return false;
        list.push_back(std::move(cp));
        return true;
    };

    // Always checkpoint payloadMin.
    if (!saveCheckpoint(checkpoints, payloadMin, consumed, produced, crc, prefix)) return false;
    uint64_t strideSectors = 16; // initial checkpoint every 16 sectors (8 KiB)
    uint64_t sectorsSinceCp = 0;

    // Keep a rolling recent checkpoint every 128 sectors (64 KiB) so the tail before k_fail is always dense.
    Checkpoint recentCp;
    bool hasRecentCp = false;

    uint64_t kUpper = payloadMin;
    uint64_t totalSectors = (payloadMax - payloadMin) / step;
    uint64_t s = 0;
    bool streamBroken = false;
    while (s < totalSectors && !streamBroken) {
        const uint64_t batchSectors = std::min<uint64_t>(totalSectors - s, std::max<uint64_t>(1, ioBlockSize / step));
        const size_t bytes = static_cast<size_t>(batchSectors * step);
        if (bytes > inBuf.size()) inBuf.resize(bytes);
        const uint64_t batchLogical = payloadMin + s * step;
        if (!cb.readExact(image, p1 + batchLogical, inBuf.data(), bytes)) return false;
        for (uint64_t b = 0; b < batchSectors; ++b) {
            const uint64_t curK = batchLogical + b * step;
            kUpper = curK;
            if (b > 0 || s > 0) {
                ++sectorsSinceCp;
                if (sectorsSinceCp >= strideSectors) {
                    if (checkpoints.size() >= maxCp - 1) {
                        // Thin out odd checkpoints to stay strictly within maximumCheckpoints.
                        std::vector<Checkpoint> thinned;
                        thinned.reserve((checkpoints.size() + 1) / 2);
                        for (size_t i = 0; i < checkpoints.size(); i += 2) {
                            thinned.push_back(std::move(checkpoints[i]));
                        }
                        checkpoints = std::move(thinned);
                        strideSectors *= 2;
                    }
                    if (!saveCheckpoint(checkpoints, curK, consumed, produced, crc, prefix)) return false;
                    sectorsSinceCp = 0;
                }
                if (((s + b) % 128) == 0) {
                    Checkpoint tmp;
                    tmp.k = curK;
                    tmp.consumed = consumed;
                    tmp.produced = produced;
                    tmp.crc = crc;
                    if (tmp.state.copyFrom(prefix)) {
                        recentCp = std::move(tmp);
                        hasRecentCp = true;
                    }
                }
            }

            const int status = feedDeflate(prefix, inBuf.data() + static_cast<size_t>(b * step),
                                           static_cast<size_t>(step), consumed, produced, crc,
                                           entry.unpacked, outBuf);
            if (status == Z_STREAM_END) {
                if (consumed == entry.packed && produced == entry.unpacked &&
                    static_cast<uint32_t>(crc) == entry.crc) {
                    // Entire deflate stream is intact in Fragment 1; split must be >= dataEnd.
                    return false;
                }
                streamBroken = true;
                break;
            }
            if (status != Z_OK) {
                streamBroken = true;
                break;
            }
            kUpper = curK + step;
        }
        s += batchSectors;
    }

    if (hasRecentCp && recentCp.k > checkpoints.back().k && recentCp.k <= kUpper) {
        checkpoints.push_back(std::move(recentCp));
    }

    auto probeSuffix = [&](const InflateState& baseState, uint64_t baseConsumed,
                           uint64_t baseProduced, uLong baseCrc, uint64_t k) -> bool {
        if (!cb.claimProbe()) return false;
        InflateState probe;
        if (!probe.copyFrom(baseState)) return false;
        uint64_t c = baseConsumed;
        uint64_t p = baseProduced;
        uLong r = baseCrc;
        uint64_t pos = k;
        bool firstRead = true;
        int status = Z_OK;
        while (pos < dataEnd) {
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(firstRead ? fastProbeSize : ioBlockSize, dataEnd - pos));
            firstRead = false;
            if (!cb.readExact(image, phys2(pos), probeBuf.data(), want)) return false;
            status = feedDeflate(probe, probeBuf.data(), want, c, p, r, entry.unpacked, outBuf);
            pos += want;
            if (status == Z_STREAM_END) break;
            if (status != Z_OK) return false;
        }
        if (status == Z_STREAM_END && c == entry.packed && p == entry.unpacked &&
            static_cast<uint32_t>(r) == entry.crc) {
            return validateCandidateSplit(image, zipCarver, p1, end, k, cb, out);
        }
        return false;
    };

    // Probe a chunk [cp.k, chunkEnd] (inclusive of chunkEnd when inclusiveEnd is true)
    // in reverse windows of 16 sectors so splits within a few KiB of k_fail are found first.
    auto probeChunk = [&](const Checkpoint& cp, uint64_t chunkEnd, bool inclusiveEnd) -> bool {
        const uint64_t totalEnd = inclusiveEnd ? chunkEnd : (chunkEnd > cp.k ? chunkEnd - step : cp.k);
        if (totalEnd < cp.k) return false;
        const uint64_t numPoints = ((totalEnd - cp.k) / step) + 1;
        constexpr uint64_t windowPoints = 16;

        uint64_t winEndIdx = numPoints;
        while (winEndIdx > 0) {
            const uint64_t winCount = std::min<uint64_t>(winEndIdx, windowPoints);
            const uint64_t winStartIdx = winEndIdx - winCount;
            const uint64_t winStartK = cp.k + winStartIdx * step;

            InflateState cur;
            if (!cur.copyFrom(cp.state)) return false;
            uint64_t c = cp.consumed;
            uint64_t p = cp.produced;
            uLong r = cp.crc;

            uint64_t pos = cp.k;
            while (pos < winStartK) {
                const size_t want = static_cast<size_t>(std::min<uint64_t>(ioBlockSize, winStartK - pos));
                if (!cb.readExact(image, p1 + pos, inBuf.data(), want)) return false;
                if (feedDeflate(cur, inBuf.data(), want, c, p, r, entry.unpacked, outBuf) != Z_OK) return false;
                pos += want;
            }

            std::vector<Checkpoint> window;
            window.reserve(static_cast<size_t>(winCount));
            for (uint64_t t = 0; t < winCount; ++t) {
                const uint64_t k = winStartK + t * step;
                if (!saveCheckpoint(window, k, c, p, r, cur)) return false;
                if (t + 1 < winCount) {
                    if (step > inBuf.size()) inBuf.resize(static_cast<size_t>(step));
                    if (!cb.readExact(image, p1 + k, inBuf.data(), static_cast<size_t>(step))) return false;
                    if (feedDeflate(cur, inBuf.data(), static_cast<size_t>(step), c, p, r, entry.unpacked, outBuf) != Z_OK) break;
                }
            }
            for (size_t i = window.size(); i-- > 0;) {
                if (probeSuffix(window[i].state, window[i].consumed, window[i].produced, window[i].crc, window[i].k)) {
                    return true;
                }
                if (!cb.check()) return false;
            }
            winEndIdx = winStartIdx;
        }
        return false;
    };

    // Walk checkpoint chunks in reverse order from kUpper down to payloadMin.
    for (size_t i = checkpoints.size(); i-- > 0;) {
        const bool isLast = (i + 1 == checkpoints.size());
        const uint64_t chunkEnd = isLast ? kUpper : checkpoints[i + 1].k;
        if (probeChunk(checkpoints[i], chunkEnd, isLast)) return true;
        if (!cb.check()) return false;
    }
    return false;
}

bool solveCaseA(const ImageReader& image, const FormatCarver* zipCarver,
                uint64_t p1, const ParsedEnd& end, CandidateBudget& cb,
                ReassembledCandidate& out) {
    uint64_t kMin = 0, kMax = 0;
    if (!computeValidSplitBounds(p1, end, image.size(), kMin, kMax)) return false;
    kMax = std::min(kMax, end.cdOffset);
    if (kMin > kMax) return false;

    const auto& entries = end.entries;
    const size_t n = entries.size();
    const uint64_t step = cb.limits.sectorSize;

    auto phys2 = [&](uint64_t logical) -> uint64_t {
        return end.physicalEndOffset - (end.eocdOffset - logical);
    };

    // Check Entry 0 at P1.
    uint64_t entry0HeaderSize = 0;
    if (!readAndMatchLocalHeader(image, p1, entries[0], entry0HeaderSize, cb)) {
        if (!cb.check()) return false;
        // Edge case: split occurred inside Entry 0's local header (possible if header > sectorSize).
        std::array<uint8_t, 30> hdr0{};
        if (!cb.readExact(image, p1, hdr0.data(), hdr0.size())) return false;
        if (le32(hdr0.data()) != localSignature) return false;
        const uint64_t fullHdr0 = 30ULL + le16(hdr0.data() + 26) + le16(hdr0.data() + 28);
        if (fullHdr0 <= step || fullHdr0 > end.cdOffset) return false;
        uint64_t firstK = 0;
        if (!alignUpSafe(std::max(kMin, step), step, firstK)) return false;
        const uint64_t lastK = alignDown(std::min(kMax, fullHdr0), step);
        for (uint64_t k = firstK; k <= lastK; k += step) {
            if (!cb.claimProbe()) return false;
            const uint64_t p2 = phys2(k);
            uint64_t checkedSize = 0;
            if (readAndMatchSplitLocalHeader(image, p1, p2, k, end.totalLength, entries[0], checkedSize, cb) &&
                validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) {
                return true;
            }
            if (!cb.check()) return false;
        }
        return false;
    }

    // Binary search for the last entry whose local header matches in Fragment 1.
    size_t lo = 0;
    size_t hi = n;
    uint64_t loHeaderSize = entry0HeaderSize;
    while (lo + 1 < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        uint64_t midHeaderSize = 0;
        const uint64_t midOffset = entries[mid].localOffset;
        if (midOffset <= kMax && midOffset <= image.size() - p1 &&
            readAndMatchLocalHeader(image, p1 + midOffset, entries[mid], midHeaderSize, cb)) {
            lo = mid;
            loHeaderSize = midHeaderSize;
        } else {
            if (!cb.check()) return false;
            hi = mid;
        }
    }

    // Check if entry hi's local header is cleanly in Fragment 2, or if entry hi's local header straddles k.
    bool headerStraddles = false;
    size_t straddleIdx = lo;
    uint64_t searchMin = entries[lo].localOffset + loHeaderSize;
    uint64_t searchMax = (hi < n) ? entries[hi].localOffset : end.cdOffset;
    if (hi < n) {
        uint64_t hiHeaderSize = 0;
        const uint64_t hiOffset = entries[hi].localOffset;
        const bool hiInFrag2 = (end.eocdOffset - hiOffset <= end.physicalEndOffset) &&
                               readAndMatchLocalHeader(image, phys2(hiOffset), entries[hi], hiHeaderSize, cb);
        if (!cb.check()) return false;
        if (!hiInFrag2) {
            // Maybe entry hi's local header straddles the split boundary!
            bool nextInFrag2 = (hi + 1 == n);
            if (!nextInFrag2) {
                uint64_t nextHdr = 0;
                const uint64_t nextOff = entries[hi + 1].localOffset;
                nextInFrag2 = (end.eocdOffset - nextOff <= end.physicalEndOffset) &&
                              readAndMatchLocalHeader(image, phys2(nextOff), entries[hi + 1], nextHdr, cb);
                if (!cb.check()) return false;
            }
            if (!nextInFrag2) return false;
            headerStraddles = true;
            straddleIdx = hi;
            searchMin = entries[hi].localOffset + 1;
            searchMax = (hi + 1 < n) ? entries[hi + 1].localOffset : end.cdOffset;
        }
    }

    searchMin = std::max(searchMin, kMin);
    searchMax = std::min(searchMax, kMax);
    if (searchMin > searchMax) return false;

    if (headerStraddles) {
        const auto& target = entries[straddleIdx];
        uint64_t firstK = 0;
        if (!alignUpSafe(searchMin, step, firstK)) return false;
        const uint64_t headerUpper = std::min<uint64_t>(searchMax, target.localOffset + 30ULL + target.name.size() + 65535ULL);
        const uint64_t lastK = alignDown(headerUpper, step);
        for (uint64_t k = firstK; k <= lastK; k += step) {
            if (!cb.claimProbe()) return false;
            if (end.eocdOffset - k > end.physicalEndOffset) continue;
            const uint64_t p2 = phys2(k);
            uint64_t checkedSize = 0;
            if (readAndMatchSplitLocalHeader(image, p1, p2, k, end.totalLength, target, checkedSize, cb) &&
                validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) {
                return true;
            }
            if (!cb.check()) return false;
        }
        return false;
    }

    const auto& entry = entries[lo];
    const uint64_t logicalNext = (hi < n) ? entries[hi].localOffset : end.cdOffset;
    const uint64_t dataStart = entry.localOffset + loHeaderSize;
    uint64_t dataEnd = 0;
    if (!addSafe(dataStart, entry.packed, dataEnd) || dataEnd > logicalNext) return false;

    // 1. Test anchor-exact boundary (e.g., split right at next entry or CD start) and any
    //    sector boundary in the data descriptor region [dataEnd, searchMax].
    if (searchMax >= kMin) {
        if (!cb.claimProbe()) return false;
        if (validateCandidateSplit(image, zipCarver, p1, end, searchMax, cb, out)) return true;
        if (!cb.check()) return false;
    }
    if (dataEnd < searchMax) {
        uint64_t descFirst = 0;
        if (alignUpSafe(std::max(kMin, dataEnd), step, descFirst)) {
            const uint64_t descLast = alignDown(searchMax, step);
            for (uint64_t k = descFirst; k <= descLast; k += step) {
                if (k == searchMax) continue;
                if (!cb.claimProbe()) return false;
                if (validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) return true;
                if (!cb.check()) return false;
            }
        }
    }

    // 2. Search sector boundaries inside entry lo's payload [dataStart, dataEnd].
    uint64_t payloadMin = 0;
    if (alignUpSafe(std::max(searchMin, dataStart), step, payloadMin)) {
        const uint64_t payloadMax = alignDown(std::min(searchMax, dataEnd), step);
        if (payloadMin <= payloadMax) {
            if (entry.method == 0) {
                if (searchStoreSplit(image, zipCarver, p1, end, entry, dataStart, payloadMin, payloadMax, cb, out)) return true;
            } else {
                if (searchDeflateSplit(image, zipCarver, p1, end, entry, dataStart, payloadMin, payloadMax, cb, out)) return true;
            }
            if (!cb.check()) return false;
        }
    }

    // 3. Fallback: if entry lo has an opaque extra field, the split could have occurred
    //    inside that extra field (so Fragment 1's header looked structurally valid).
    const uint64_t extraStart = entry.localOffset + 30ULL + entry.name.size();
    if (loHeaderSize > 30ULL + entry.name.size() && dataStart > extraStart) {
        uint64_t firstK = 0;
        if (alignUpSafe(std::max(kMin, extraStart + 1), step, firstK)) {
            const uint64_t lastK = alignDown(std::min(kMax, dataStart - 1), step);
            for (uint64_t k = firstK; k <= lastK; k += step) {
                if (!cb.claimProbe()) return false;
                if (end.eocdOffset - k > end.physicalEndOffset) continue;
                const uint64_t p2 = phys2(k);
                uint64_t checkedSize = 0;
                if (readAndMatchSplitLocalHeader(image, p1, p2, k, end.totalLength, entry, checkedSize, cb) &&
                    validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) {
                    return true;
                }
                if (!cb.check()) return false;
            }
        }
    }
    return false;
}

bool quickVerifySplitDirectory(const ImageReader& image, uint64_t p1, const ParsedEnd& end,
                               uint64_t k, CandidateBudget& cb) {
    if (end.eocdOffset < k) return false;
    const uint64_t delta = end.eocdOffset - k;
    if (end.physicalEndOffset < delta) return false;
    const uint64_t p2 = end.physicalEndOffset - delta;
    const uint64_t secondLen = end.totalLength - k;
    if (p2 > image.size() || secondLen > image.size() - p2) return false;

    RecoveryCandidate temp;
    temp.startOffset = p1;
    temp.logicalSize = end.totalLength;
    temp.extents = {{p1, k, false}, {p2, secondLen, false}};
    CandidateReader reader(image, temp, cb.globalBudget);
    if (!reader.valid()) return false;

    if (end.cdSize > cb.limits.maximumRereadBytesPerCandidate - cb.rereadBytes) {
        cb.stopReason = "reassembly_reread_limit";
        return false;
    }
    std::vector<uint8_t> cd(static_cast<size_t>(end.cdSize));
    std::string error;
    if (!reader.readExact(end.cdOffset, cd.data(), cd.size(), error)) return false;
    cb.rereadBytes += cd.size();

    size_t pos = 0;
    uint64_t count = 0;
    while (pos < cd.size() && count < end.entryCount) {
        if (cd.size() - pos < 46) return false;
        const uint8_t* hdr = cd.data() + pos;
        if (le32(hdr) != centralSignature) return false;
        const size_t recSize = 46 + le16(hdr + 28) + le16(hdr + 30) + le16(hdr + 32);
        if (recSize > cd.size() - pos) return false;
        pos += recSize;
        ++count;
    }
    if (pos != cd.size() || count != end.entryCount) return false;

    // Also verify ZIP64 end/locator if ZIP64.
    if (end.isZip64) {
        std::array<uint8_t, 56> z64{};
        if (56 > cb.limits.maximumRereadBytesPerCandidate - cb.rereadBytes) {
            cb.stopReason = "reassembly_reread_limit";
            return false;
        }
        if (!reader.readExact(end.zip64Offset, z64.data(), z64.size(), error)) return false;
        cb.rereadBytes += z64.size();
        if (le32(z64.data()) != zip64Signature) return false;
    }
    return true;
}

bool solveCaseB(const ImageReader& image, const FormatCarver* zipCarver,
                uint64_t p1, const ParsedEnd& end, CandidateBudget& cb,
                ReassembledCandidate& out) {
    uint64_t kMin = 0, kMax = 0;
    if (!computeValidSplitBounds(p1, end, image.size(), kMin, kMax)) return false;
    const uint64_t step = cb.limits.sectorSize;
    const uint64_t loBound = std::max(kMin, end.hasForcedP1 ? (end.zip64Offset + 1) : (end.cdOffset + 1));
    const uint64_t hiBound = std::min(kMax, end.eocdOffset);
    uint64_t firstK = 0;
    if (!alignUpSafe(loBound, step, firstK)) return false;
    const uint64_t lastK = alignDown(hiBound, step);
    if (firstK > lastK) return false;

    // Walk Central Directory forward in Fragment 1 to find where CD breaks.
    uint64_t cdPos = end.cdOffset;
    const uint64_t cdEnd = end.cdOffset + end.cdSize;
    while (cdPos + 46 <= cdEnd && p1 + cdPos + 46 <= image.size()) {
        std::array<uint8_t, 46> hdr{};
        if (!cb.readExact(image, p1 + cdPos, hdr.data(), hdr.size())) {
            if (!cb.check()) return false;
            break;
        }
        if (le32(hdr.data()) != centralSignature) break;
        const uint64_t recSize = 46ULL + le16(hdr.data() + 28) + le16(hdr.data() + 30) + le16(hdr.data() + 32);
        if (recSize > cdEnd - cdPos) break;
        cdPos += recSize;
    }

    uint64_t pivot = alignDown(std::min(lastK, std::max(firstK, cdPos)), step);
    // Probe backwards from pivot down to firstK, then forwards from pivot + step to lastK.
    for (uint64_t k = pivot; ; k -= step) {
        if (!cb.claimProbe()) return false;
        if (quickVerifySplitDirectory(image, p1, end, k, cb) &&
            validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) {
            return true;
        }
        if (!cb.check()) return false;
        if (k == firstK) break;
    }
    for (uint64_t k = pivot + step; k <= lastK; k += step) {
        if (!cb.claimProbe()) return false;
        if (quickVerifySplitDirectory(image, p1, end, k, cb) &&
            validateCandidateSplit(image, zipCarver, p1, end, k, cb, out)) {
            return true;
        }
        if (!cb.check()) return false;
    }
    return false;
}
} // namespace

ReassemblyOutcome ZipReassembler::reassemble(const ImageReader& image,
                                             const ZipAnchorIndex& anchors,
                                             const PhysicalCoverage& existingZipCoverage,
                                             const FormatCarver* zipCarver,
                                             const ZipLimits& zipLimits,
                                             const ReassemblyLimits& limits,
                                             WorkBudget* budget) {
    ReassemblyOutcome outcome;
    outcome.stats.anchors = anchors.totalRecorded;
    if (!limits.enabled || limits.sectorSize == 0 || !zipCarver) return outcome;
    if (anchors.truncated) outcome.stopReason = "reassembly_anchor_limit";
    if (anchors.locals.empty() || anchors.ends.empty()) return outcome;
    if (budget && !budget->check()) return outcome;

    PhysicalCoverage claimed = existingZipCoverage;
    const auto ends = parseEnds(image, anchors, claimed, zipLimits, budget);
    outcome.stats.endsParsed = ends.size();
    if (ends.empty() || (budget && !budget->check())) return outcome;

    // Index uncovered local headers by (method, flags, timestamp, nameLen) for O(1) pairing.
    std::unordered_map<LocalKey, std::vector<LocalHead>, LocalKeyHash> localIndex;
    const size_t maxPrefix = limits.sectorSize > 30
                                 ? static_cast<size_t>(std::min<uint64_t>(limits.sectorSize - 30, 512))
                                 : 0;
    for (uint64_t p1 : anchors.locals) {
        if (budget && !budget->check()) break;
        if (p1 > image.size() || image.size() - p1 < 30) continue;
        if (claimed.overlaps({{p1, 4, false}})) continue;
        std::array<uint8_t, 30> hdr{};
        std::string error;
        if (!image.readExact(p1, hdr.data(), hdr.size(), error)) continue;
        if (le32(hdr.data()) != localSignature) continue;
        const uint16_t version = le16(hdr.data() + 4);
        const uint16_t flags = le16(hdr.data() + 6);
        const uint16_t method = le16(hdr.data() + 8);
        if (!supportedEntryFields(flags, method, version)) continue;

        LocalHead head;
        head.physicalOffset = p1;
        head.version = version;
        head.flags = flags;
        head.method = method;
        head.timestamp = le32(hdr.data() + 10);
        head.crc32 = le32(hdr.data() + 14);
        head.packed32 = le32(hdr.data() + 18);
        head.unpacked32 = le32(hdr.data() + 22);
        head.nameLen = le16(hdr.data() + 26);
        head.extraLen = le16(hdr.data() + 28);
        const size_t prefixLen = std::min<size_t>(head.nameLen, maxPrefix);
        if (prefixLen > 0 && p1 + 30 + prefixLen <= image.size()) {
            head.namePrefix.resize(prefixLen);
            if (!image.readExact(p1 + 30, head.namePrefix.data(), prefixLen, error)) continue;
        }
        LocalKey key{head.method, head.flags, head.timestamp, head.nameLen};
        localIndex[key].push_back(std::move(head));
    }

    auto recordUnresolved = [&](uint64_t p1, const ParsedEnd& end, const CandidateBudget& cb) {
        ReassemblyUnresolved u;
        u.candidate.formatId = "zip";
        u.candidate.startOffset = p1;
        u.candidate.logicalSize = end.totalLength;
        u.candidate.method = RecoveryMethod::RawReassembled;
        u.candidate.evidence.push_back(
            {"two_fragment_reassembly", 0,
             "eocd_offset=" + std::to_string(end.physicalEndOffset) +
             ", probes=" + std::to_string(cb.probes) +
             ", reread_bytes=" + std::to_string(cb.rereadBytes)});
        u.stopReason = cb.stopReason;
        u.detail = cb.stopReason + " (eocd at " + std::to_string(end.physicalEndOffset) + ")";
        outcome.unresolved.push_back(std::move(u));
        ++outcome.stats.unresolved;
    };

    const auto phaseStarted = budget ? budget->now() : WorkBudget::Clock::now();
    auto phaseBudgetOk = [&]() -> bool {
        if (budget && !budget->check()) return false;
        if (limits.totalTimeLimit.count() > 0) {
            const auto now = budget ? budget->now() : WorkBudget::Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - phaseStarted) >=
                limits.totalTimeLimit) {
                if (outcome.stopReason.empty()) outcome.stopReason = "reassembly_time_limit";
                return false;
            }
        }
        return true;
    };

    bool hitHypothesisLimit = false;
    for (const auto& end : ends) {
        if (!phaseBudgetOk()) break;
        if (hitHypothesisLimit) break;
        if (claimed.overlaps({{end.physicalEndOffset, 22, false}})) continue;

        if (end.cdInFragment2) {
            const auto& entry0 = end.entries[0];
            if (entry0.name.size() > 0xffff) continue;
            LocalKey key{entry0.method, entry0.flags, entry0.timestamp, static_cast<uint16_t>(entry0.name.size())};
            auto it = localIndex.find(key);
            if (it == localIndex.end()) continue;

            for (const auto& head : it->second) {
                if (!phaseBudgetOk()) break;
                const uint64_t p1 = head.physicalOffset;
                if (claimed.overlaps({{p1, 4, false}})) continue;
                if (!nonOverlappingFragments(p1, end, image.size())) continue;
                // Quick prefix name comparison before spending a hypothesis slot.
                if (!head.namePrefix.empty() &&
                    !std::equal(head.namePrefix.begin(), head.namePrefix.end(), entry0.name.begin())) {
                    continue;
                }
                if (!(head.flags & 8U)) {
                    if (head.crc32 != entry0.crc) continue;
                    if (head.packed32 != sentinel32 && head.packed32 != entry0.packed) continue;
                    if (head.unpacked32 != sentinel32 && head.unpacked32 != entry0.unpacked) continue;
                }

                if (outcome.stats.hypothesesTried >= limits.maximumHypotheses) {
                    hitHypothesisLimit = true;
                    if (outcome.stopReason.empty()) outcome.stopReason = "reassembly_hypothesis_limit";
                    break;
                }
                ++outcome.stats.hypothesesTried;

                CandidateBudget cb(limits, budget);
                ReassembledCandidate found;
                const bool ok = solveCaseA(image, zipCarver, p1, end, cb, found);
                outcome.stats.splitProbes += cb.probes;
                outcome.stats.rereadBytes += cb.rereadBytes;
                if (ok) {
                    claimed.add(found.candidate.extents);
                    outcome.recovered.push_back(std::move(found));
                    ++outcome.stats.recovered;
                    break;
                }
                if (!cb.ioError.empty()) {
                    outcome.ioError = cb.ioError;
                    return outcome;
                }
                if (cb.isCandidateLimit()) {
                    recordUnresolved(p1, end, cb);
                }
            }
        } else {
            // Case B: Central Directory (or ZIP64 EOCD) is split across Fragment 1 and Fragment 2.
            std::vector<uint64_t> candidateP1s;
            if (end.hasForcedP1) {
                candidateP1s.push_back(end.forcedP1);
            } else {
                for (uint64_t dirPos : anchors.directories) {
                    if (dirPos < end.cdOffset) continue;
                    const uint64_t p1 = dirPos - end.cdOffset;
                    if (std::binary_search(anchors.locals.begin(), anchors.locals.end(), p1)) {
                        candidateP1s.push_back(p1);
                    }
                }
                // Handle rare case where PK\x01\x02 itself straddles a sector boundary.
                const uint64_t rem = end.cdOffset % limits.sectorSize;
                if (rem >= limits.sectorSize - 3) {
                    uint64_t splitAt = 0;
                    if (alignUpSafe(end.cdOffset, limits.sectorSize, splitAt) &&
                        end.eocdOffset >= splitAt && end.physicalEndOffset >= end.eocdOffset - splitAt) {
                        const uint64_t p2 = end.physicalEndOffset - (end.eocdOffset - splitAt);
                        const uint64_t inFrag1 = splitAt - end.cdOffset;
                        const uint64_t inFrag2 = 4 - inFrag1;
                        static constexpr uint8_t cdSig[4] = {0x50, 0x4b, 0x01, 0x02};
                        std::array<uint8_t, 4> tail{};
                        std::string error;
                        if (p2 + inFrag2 <= image.size() &&
                            image.readExact(p2, tail.data(), static_cast<size_t>(inFrag2), error) &&
                            std::equal(cdSig + inFrag1, cdSig + 4, tail.begin())) {
                            for (uint64_t p1 : anchors.locals) {
                                if (p1 + end.cdOffset + inFrag1 > image.size()) continue;
                                std::array<uint8_t, 4> headBytes{};
                                if (image.readExact(p1 + end.cdOffset, headBytes.data(),
                                                    static_cast<size_t>(inFrag1), error) &&
                                    std::equal(cdSig, cdSig + inFrag1, headBytes.begin())) {
                                    candidateP1s.push_back(p1);
                                }
                            }
                        }
                    }
                }
                std::sort(candidateP1s.begin(), candidateP1s.end());
                candidateP1s.erase(std::unique(candidateP1s.begin(), candidateP1s.end()), candidateP1s.end());
            }

            for (uint64_t p1 : candidateP1s) {
                if (!phaseBudgetOk()) break;
                if (claimed.overlaps({{p1, 4, false}})) continue;
                if (!nonOverlappingFragments(p1, end, image.size())) continue;
                if (outcome.stats.hypothesesTried >= limits.maximumHypotheses) {
                    hitHypothesisLimit = true;
                    if (outcome.stopReason.empty()) outcome.stopReason = "reassembly_hypothesis_limit";
                    break;
                }
                ++outcome.stats.hypothesesTried;

                CandidateBudget cb(limits, budget);
                ReassembledCandidate found;
                const bool ok = solveCaseB(image, zipCarver, p1, end, cb, found);
                outcome.stats.splitProbes += cb.probes;
                outcome.stats.rereadBytes += cb.rereadBytes;
                if (ok) {
                    claimed.add(found.candidate.extents);
                    outcome.recovered.push_back(std::move(found));
                    ++outcome.stats.recovered;
                    break;
                }
                if (!cb.ioError.empty()) {
                    outcome.ioError = cb.ioError;
                    return outcome;
                }
                if (cb.isCandidateLimit()) {
                    recordUnresolved(p1, end, cb);
                }
            }
        }
    }
    return outcome;
}
