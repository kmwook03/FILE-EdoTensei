#include "volume.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace {
uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t le32(const uint8_t* p) {
    return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}
uint64_t le64(const uint8_t* p) {
    return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

bool mulSafe(uint64_t a, uint64_t b, uint64_t& out) {
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a) return false;
    out = a * b;
    return true;
}

bool looksLikeDirectVbr(const uint8_t* sector) {
    if (sector[510] != 0x55 || sector[511] != 0xaa) return false;
    if (std::memcmp(sector + 3, "NTFS    ", 8) == 0) return true;
    if (std::memcmp(sector + 3, "EXFAT   ", 8) == 0) return true;
    // FAT32 BPB heuristic: valid sector/cluster geometry, rootEntryCount==0, fatSize16==0, fatSize32>0.
    const uint16_t bps = le16(sector + 11);
    const uint8_t spc = sector[13];
    const uint16_t reserved = le16(sector + 14);
    const uint8_t numFats = sector[16];
    const uint16_t rootEntries = le16(sector + 17);
    const uint16_t fat16 = le16(sector + 22);
    const uint32_t fat32 = le32(sector + 36);
    const uint32_t rootCluster = le32(sector + 44);
    if (bps >= 512 && bps <= 4096 && (bps & (bps - 1)) == 0 &&
        spc >= 1 && spc <= 128 && (spc & (spc - 1)) == 0 &&
        reserved >= 1 && (numFats == 1 || numFats == 2) &&
        rootEntries == 0 && fat16 == 0 && fat32 > 0 && rootCluster >= 2) {
        return true;
    }
    return false;
}

bool isZeroGuid(const uint8_t* guid) {
    for (size_t i = 0; i < 16; ++i) {
        if (guid[i] != 0) return false;
    }
    return true;
}

bool parseGptHeaderAt(const ImageReader& image, uint64_t headerLba, uint64_t sectorSize,
                      std::vector<VolumeSlice>& slices, std::string& warning) {
    uint64_t headerOffset = 0;
    if (!mulSafe(headerLba, sectorSize, headerOffset)) return false;
    if (headerOffset > image.size() || image.size() - headerOffset < 92) return false;

    const size_t readSize = static_cast<size_t>(std::min<uint64_t>(sectorSize, image.size() - headerOffset));
    std::vector<uint8_t> hdr(readSize);
    std::string error;
    if (!image.readExact(headerOffset, hdr.data(), hdr.size(), error)) return false;

    if (std::memcmp(hdr.data(), "EFI PART", 8) != 0) return false;
    const uint32_t headerSize = le32(hdr.data() + 12);
    if (headerSize < 92 || headerSize > hdr.size()) {
        warning = "invalid GPT header size";
        return false;
    }
    const uint32_t expectedHeaderCrc = le32(hdr.data() + 16);
    std::vector<uint8_t> crcCopy(hdr.begin(), hdr.begin() + static_cast<std::ptrdiff_t>(headerSize));
    crcCopy[16] = crcCopy[17] = crcCopy[18] = crcCopy[19] = 0;
    const uint32_t actualHeaderCrc = static_cast<uint32_t>(
        crc32(0, crcCopy.data(), static_cast<uInt>(crcCopy.size())));
    if (actualHeaderCrc != expectedHeaderCrc) {
        warning = "GPT header CRC32 mismatch";
        return false;
    }

    const uint64_t myLba = le64(hdr.data() + 24);
    const uint64_t firstUsableLba = le64(hdr.data() + 40);
    const uint64_t lastUsableLba = le64(hdr.data() + 48);
    const uint64_t entryLba = le64(hdr.data() + 72);
    const uint32_t entryCount = le32(hdr.data() + 80);
    const uint32_t entrySize = le32(hdr.data() + 84);
    const uint32_t expectedArrayCrc = le32(hdr.data() + 88);

    if (myLba != headerLba) {
        warning = "GPT MyLBA mismatch";
        return false;
    }
    if (firstUsableLba > lastUsableLba) {
        warning = "GPT usable LBA range invalid";
        return false;
    }
    if (entryCount == 0 || entryCount > 4096 ||
        entrySize < 128 || entrySize > 1024 || (entrySize & (entrySize - 1)) != 0) {
        warning = "unsupported or invalid GPT partition array geometry";
        return false;
    }
    uint64_t arrayOffset = 0, arrayBytes = 0;
    if (!mulSafe(entryLba, sectorSize, arrayOffset) ||
        !mulSafe(entryCount, entrySize, arrayBytes) ||
        arrayBytes > 4 * 1024 * 1024 ||
        arrayOffset > image.size() || arrayBytes > image.size() - arrayOffset) {
        warning = "GPT partition array outside image";
        return false;
    }

    std::vector<uint8_t> entries(static_cast<size_t>(arrayBytes));
    if (!image.readExact(arrayOffset, entries.data(), entries.size(), error)) {
        warning = "cannot read GPT partition array";
        return false;
    }
    const uint32_t actualArrayCrc = static_cast<uint32_t>(
        crc32(0, entries.data(), static_cast<uInt>(entries.size())));
    if (actualArrayCrc != expectedArrayCrc) {
        warning = "GPT partition array CRC32 mismatch";
        return false;
    }

    slices.clear();
    for (uint32_t i = 0; i < entryCount; ++i) {
        const uint8_t* entry = entries.data() + static_cast<size_t>(i) * entrySize;
        if (isZeroGuid(entry)) continue;
        const uint64_t startLba = le64(entry + 32);
        const uint64_t endLba = le64(entry + 40);
        if (startLba < firstUsableLba || endLba > lastUsableLba || startLba > endLba) continue;
        const uint64_t lbaCount = endLba - startLba + 1;
        uint64_t offset = 0, length = 0;
        if (!mulSafe(startLba, sectorSize, offset) || !mulSafe(lbaCount, sectorSize, length)) continue;
        if (offset > image.size() || length == 0 || length > image.size() - offset) continue;
        slices.push_back({offset, length, "gpt", i + 1});
    }
    return true;
}
} // namespace

bool VolumeScanner::parseGpt(const ImageReader& image, std::vector<VolumeSlice>& slices, std::string& warning) {
    warning.clear();
    slices.clear();
    for (uint64_t sectorSize : {512ULL, 4096ULL}) {
        if (image.size() < sectorSize * 2) continue;
        std::string primaryWarning;
        if (parseGptHeaderAt(image, 1, sectorSize, slices, primaryWarning)) return true;
        // Try Backup GPT header at the last sector if primary header was absent or damaged.
        const uint64_t lastLba = (image.size() / sectorSize) - 1;
        if (lastLba > 1) {
            std::string backupWarning;
            if (parseGptHeaderAt(image, lastLba, sectorSize, slices, backupWarning)) {
                if (!primaryWarning.empty()) warning = "primary GPT invalid (" + primaryWarning + "); used backup GPT";
                return true;
            }
        }
        if (!primaryWarning.empty() && warning.empty()) warning = primaryWarning;
    }
    return false;
}

bool VolumeScanner::parseMbr(const ImageReader& image, std::vector<VolumeSlice>& slices, std::string& warning) {
    warning.clear();
    slices.clear();
    if (image.size() < 512) return false;
    std::array<uint8_t, 512> mbr{};
    std::string error;
    if (!image.readExact(0, mbr.data(), mbr.size(), error)) return false;
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) return false;

    for (uint32_t i = 0; i < 4; ++i) {
        const size_t base = 446 + static_cast<size_t>(i) * 16;
        const uint8_t type = mbr[base + 4];
        if (type == 0x00 || type == 0xee || type == 0x05 || type == 0x0f) continue;
        const uint64_t startLba = le32(mbr.data() + base + 8);
        const uint64_t sectorCount = le32(mbr.data() + base + 12);
        if (startLba == 0 || sectorCount == 0) continue;
        uint64_t offset = 0, length = 0;
        if (!mulSafe(startLba, 512ULL, offset) || !mulSafe(sectorCount, 512ULL, length)) continue;
        if (offset >= image.size() || length == 0 || length > image.size() - offset) continue;
        slices.push_back({offset, length, "mbr", i + 1});
    }
    return !slices.empty();
}

std::vector<VolumeSlice> VolumeScanner::discover(const ImageReader& image, std::string& warning) {
    warning.clear();
    std::vector<VolumeSlice> slices;
    if (image.size() < 512) return slices;

    std::array<uint8_t, 512> first{};
    std::string error;
    if (image.readExact(0, first.data(), first.size(), error) && looksLikeDirectVbr(first.data())) {
        slices.push_back({0, image.size(), "direct", 0});
        return slices;
    }

    if (parseGpt(image, slices, warning)) return slices;
    std::string mbrWarning;
    if (parseMbr(image, slices, mbrWarning)) return slices;
    if (warning.empty()) warning = mbrWarning;
    // Allow filesystem readers to inspect offset 0 directly (e.g., exFAT backup boot sector).
    slices.push_back({0, image.size(), "direct", 0});
    return slices;
}
