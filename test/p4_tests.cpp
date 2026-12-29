#include "fs_readers.hpp"
#include "volume.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
int failures = 0;
void expect(bool condition, const std::string& message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}

struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        char pattern[] = "/tmp/fileedo-p4-unit-XXXXXX";
        const char* directory = mkdtemp(pattern);
        if (!directory) throw std::runtime_error("cannot create temporary directory");
        path = directory;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

void put(std::vector<uint8_t>& buf, size_t at, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) buf[at + i] = static_cast<uint8_t>(value >> (8 * i));
}

void writeBytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("cannot write fixture");
}

std::vector<uint8_t> buildGptImage(uint64_t sectorSize, uint64_t totalSectors,
                                   uint64_t partStartLba, uint64_t partEndLba,
                                   bool writeBackup = true) {
    std::vector<uint8_t> img(static_cast<size_t>(totalSectors * sectorSize), 0);
    // Protective MBR at LBA 0
    img[446 + 4] = 0xee;
    put(img, 446 + 8, 1, 4);
    put(img, 446 + 12, std::min<uint64_t>(totalSectors - 1, 0xffffffffULL), 4);
    img[510] = 0x55;
    img[511] = 0xaa;

    const uint32_t entryCount = 4;
    const uint32_t entrySize = 128;
    std::vector<uint8_t> entries(entryCount * entrySize, 0);
    // Basic Data Partition GUID: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
    static constexpr uint8_t basicDataGuid[16] = {
        0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
        0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
    std::memcpy(entries.data(), basicDataGuid, 16);
    entries[16] = 0x01; // unique GUID non-zero
    put(entries, 32, partStartLba, 8);
    put(entries, 40, partEndLba, 8);
    const uint32_t arrayCrc = static_cast<uint32_t>(
        crc32(0, entries.data(), static_cast<uInt>(entries.size())));

    const uint64_t primaryEntryLba = 2;
    const uint64_t backupHeaderLba = totalSectors - 1;
    const uint64_t backupEntryLba = totalSectors - 2;
    const uint64_t firstUsable = 4;
    const uint64_t lastUsable = totalSectors - 3;

    auto writeHeader = [&](uint64_t myLba, uint64_t altLba, uint64_t entryLba) {
        std::vector<uint8_t> hdr(92, 0);
        std::memcpy(hdr.data(), "EFI PART", 8);
        put(hdr, 8, 0x00010000, 4);
        put(hdr, 12, 92, 4);
        put(hdr, 24, myLba, 8);
        put(hdr, 32, altLba, 8);
        put(hdr, 40, firstUsable, 8);
        put(hdr, 48, lastUsable, 8);
        hdr[56] = 0x42; // disk GUID
        put(hdr, 72, entryLba, 8);
        put(hdr, 80, entryCount, 4);
        put(hdr, 84, entrySize, 4);
        put(hdr, 88, arrayCrc, 4);
        const uint32_t hdrCrc = static_cast<uint32_t>(crc32(0, hdr.data(), static_cast<uInt>(hdr.size())));
        put(hdr, 16, hdrCrc, 4);
        std::memcpy(img.data() + static_cast<size_t>(myLba * sectorSize), hdr.data(), hdr.size());
        std::memcpy(img.data() + static_cast<size_t>(entryLba * sectorSize), entries.data(), entries.size());
    };

    writeHeader(1, backupHeaderLba, primaryEntryLba);
    if (writeBackup) writeHeader(backupHeaderLba, 1, backupEntryLba);
    return img;
}

void volumeScannerTests() {
    TemporaryDirectory tmp;
    ImageReader image;
    std::string error, warning;

    // 1. Valid 512-byte GPT image
    auto gpt512 = buildGptImage(512, 64, 16, 47, true);
    const auto p512 = tmp.path / "gpt512.img";
    writeBytes(p512, gpt512);
    expect(image.open(p512.string(), error), "gpt512 opens");
    auto slices = VolumeScanner::discover(image, warning);
    expect(slices.size() == 1 && slices[0].scheme == "gpt" &&
           slices[0].offset == 16 * 512 && slices[0].length == 32 * 512,
           "512-byte GPT partition discovered accurately");

    // 2. Corrupt primary GPT header -> falls back to Backup GPT
    auto backupGpt = gpt512;
    backupGpt[512 + 20] ^= 0xff; // break primary CRC
    const auto pBackup = tmp.path / "gpt-backup.img";
    writeBytes(pBackup, backupGpt);
    expect(image.open(pBackup.string(), error), "backup GPT image opens");
    slices = VolumeScanner::discover(image, warning);
    expect(slices.size() == 1 && slices[0].scheme == "gpt" &&
           slices[0].offset == 16 * 512 && !warning.empty(),
           "corrupt primary GPT falls back to backup GPT with warning");

    // 3. Corrupt both primary and backup GPT -> parseGpt fails
    auto badBoth = backupGpt;
    badBoth[63 * 512 + 20] ^= 0xff;
    const auto pBad = tmp.path / "gpt-bad.img";
    writeBytes(pBad, badBoth);
    expect(image.open(pBad.string(), error), "bad GPT image opens");
    expect(!VolumeScanner::parseGpt(image, slices, warning), "corrupt primary+backup GPT rejected");

    // 4. Corrupt GPT partition array CRC32 -> rejected
    auto badArr = buildGptImage(512, 64, 16, 47, false);
    badArr[2 * 512 + 100] ^= 0x01;
    const auto pBadArr = tmp.path / "gpt-bad-arr.img";
    writeBytes(pBadArr, badArr);
    expect(image.open(pBadArr.string(), error), "bad GPT array image opens");
    expect(!VolumeScanner::parseGpt(image, slices, warning) &&
           warning.find("CRC32") != std::string::npos,
           "corrupt GPT partition array CRC32 rejected");

    // 5. Valid 4096-byte (4Kn) GPT image
    auto gpt4k = buildGptImage(4096, 32, 8, 23, true);
    const auto p4k = tmp.path / "gpt4k.img";
    writeBytes(p4k, gpt4k);
    expect(image.open(p4k.string(), error), "gpt4k opens");
    slices = VolumeScanner::discover(image, warning);
    expect(slices.size() == 1 && slices[0].scheme == "gpt" &&
           slices[0].offset == 8 * 4096 && slices[0].length == 16 * 4096,
           "4096-byte sector GPT partition discovered accurately");

    // 6. MBR multi-partition discovery + out-of-bounds partition skipped
    std::vector<uint8_t> mbr(64 * 512, 0);
    mbr[446 + 4] = 0x0c; // FAT32 LBA
    put(mbr, 446 + 8, 8, 4);
    put(mbr, 446 + 12, 20, 4);
    mbr[446 + 16 + 4] = 0x07; // exFAT/NTFS
    put(mbr, 446 + 16 + 8, 32, 4);
    put(mbr, 446 + 16 + 12, 24, 4);
    mbr[446 + 32 + 4] = 0x07; // out-of-bounds
    put(mbr, 446 + 32 + 8, 60, 4);
    put(mbr, 446 + 32 + 12, 100, 4);
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    const auto pMbr = tmp.path / "mbr.img";
    writeBytes(pMbr, mbr);
    expect(image.open(pMbr.string(), error), "mbr image opens");
    slices = VolumeScanner::discover(image, warning);
    expect(slices.size() == 2 && slices[0].scheme == "mbr" &&
           slices[0].offset == 8 * 512 && slices[1].offset == 32 * 512,
           "MBR discovers valid primary partitions and skips out-of-bounds entry");
}

void fat32ChainTests() {
    std::map<uint32_t, uint32_t> table = {
        {2, 5}, {5, 3}, {3, 0x0fffffffU}, // valid 3-cluster fragmented chain
        {10, 11}, {11, 10},               // loop
        {20, 0x0ffffff7U},                // bad cluster
        {30, 999},                        // out of range
        {40, 0x0ffffff8U}                 // 1 cluster only (early EOC for 2-cluster file)
    };
    auto reader = [&](uint32_t c, uint32_t& out) {
        auto it = table.find(c);
        if (it == table.end()) return false;
        out = it->second;
        return true;
    };
    std::vector<uint32_t> chain;
    std::string err;
    expect(Fat32Reader::followClusterChain(reader, 2, 100, 3, chain, err) &&
           chain == std::vector<uint32_t>({2, 5, 3}),
           "FAT32 valid fragmented cluster chain resolved");
    expect(!Fat32Reader::followClusterChain(reader, 10, 100, 3, chain, err) &&
           err.find("loop") != std::string::npos,
           "FAT32 cluster loop rejected");
    expect(!Fat32Reader::followClusterChain(reader, 20, 100, 2, chain, err) &&
           err.find("bad") != std::string::npos,
           "FAT32 bad cluster rejected");
    expect(!Fat32Reader::followClusterChain(reader, 30, 100, 2, chain, err) &&
           err.find("range") != std::string::npos,
           "FAT32 out-of-range cluster rejected");
    expect(!Fat32Reader::followClusterChain(reader, 40, 100, 2, chain, err) &&
           err.find("ended before") != std::string::npos,
           "FAT32 early EOC rejected");
}

void exfatChecksTests() {
    TemporaryDirectory tmp;
    // Build minimal valid exFAT volume with Main + Backup boot regions.
    const size_t bps = 512;
    const size_t totalSectors = 128;
    std::vector<uint8_t> vol(totalSectors * bps, 0);
    auto fillBootRegion = [&](size_t startSector) {
        size_t base = startSector * bps;
        vol[base + 0] = 0xeb;
        vol[base + 1] = 0x76;
        vol[base + 2] = 0x90;
        std::memcpy(vol.data() + base + 3, "EXFAT   ", 8);
        put(vol, base + 72, totalSectors, 8); // VolumeLength
        put(vol, base + 80, 24, 4);           // FatOffset
        put(vol, base + 84, 8, 4);            // FatLength
        put(vol, base + 88, 32, 4);           // ClusterHeapOffset
        put(vol, base + 92, 96, 4);           // ClusterCount (1 sector/cluster)
        put(vol, base + 96, 2, 4);            // FirstClusterOfRootDirectory
        vol[base + 108] = 9;                  // 512 bytes/sector
        vol[base + 109] = 0;                  // 1 sector/cluster
        vol[base + 110] = 1;                  // NumberOfFats
        vol[base + 510] = 0x55;
        vol[base + 511] = 0xaa;
        const uint32_t sum = ExfatReader::bootChecksum(vol.data() + base, bps);
        for (size_t off = 0; off < bps; off += 4) {
            put(vol, base + 11 * bps + off, sum, 4);
        }
    };
    fillBootRegion(0);
    fillBootRegion(12);

    const auto pValid = tmp.path / "exfat-valid.img";
    writeBytes(pValid, vol);
    ImageReader image;
    std::string error;
    expect(image.open(pValid.string(), error), "exfat fixture opens");
    ExfatReader reader;
    expect(reader.detectVolumeAt(image, 0, vol.size(), error) && !reader.usedBackupBoot(),
           "valid exFAT main boot region detected");

    // Corrupt main boot sector checksum -> should fall back to Backup Boot Region!
    vol[11 * bps] ^= 0xff;
    const auto pBackup = tmp.path / "exfat-backup.img";
    writeBytes(pBackup, vol);
    expect(image.open(pBackup.string(), error), "exfat backup fixture opens");
    expect(reader.detectVolumeAt(image, 0, vol.size(), error) && reader.usedBackupBoot(),
           "damaged exFAT main boot region falls back to backup boot region");

    // Corrupt backup boot region too -> must reject!
    vol[23 * bps] ^= 0xff;
    const auto pBad = tmp.path / "exfat-bad.img";
    writeBytes(pBad, vol);
    expect(image.open(pBad.string(), error), "exfat bad fixture opens");
    expect(!reader.detectVolumeAt(image, 0, vol.size(), error),
           "exFAT with both primary and backup checksums corrupt is rejected");

    // Verify entry set checksum matches both active and deleted (cleared InUse bit) sets.
    std::vector<uint8_t> set(3 * 32, 0);
    set[0] = 0x85; set[1] = 2;
    set[32] = 0xc0; set[33] = 3; set[35] = 4;
    set[64] = 0xc1; set[66] = 'a'; set[68] = '.'; set[70] = 'z'; set[72] = 'p';
    const uint16_t activeSum = ExfatReader::entrySetChecksum(set.data(), 3, false);
    set[0] = 0x05; set[32] = 0x40; set[64] = 0x41; // mark deleted without recomputing checksum
    expect(ExfatReader::entrySetChecksum(set.data(), 3, true) == activeSum,
           "exFAT deleted entry set restores InUse bits for checksum verification");

    // exFAT FAT chain loop / bad / OOB / early EOC checks
    std::map<uint32_t, uint32_t> fat = {{2, 4}, {4, 2}, {6, 0xfffffff7U}, {8, 500}, {9, 0xffffffffU}};
    auto fatRead = [&](uint32_t c, uint32_t& out) {
        auto it = fat.find(c);
        if (it == fat.end()) return false;
        out = it->second;
        return true;
    };
    std::vector<uint32_t> chain;
    expect(!ExfatReader::followFatChain(fatRead, 2, 100, 3, chain, error), "exFAT loop rejected");
    expect(!ExfatReader::followFatChain(fatRead, 6, 100, 2, chain, error), "exFAT bad cluster rejected");
    expect(!ExfatReader::followFatChain(fatRead, 8, 100, 2, chain, error), "exFAT OOB cluster rejected");
    expect(!ExfatReader::followFatChain(fatRead, 9, 100, 2, chain, error), "exFAT early EOC rejected");
}
} // namespace

int main() {
    volumeScannerTests();
    fat32ChainTests();
    exfatChecksTests();
    if (failures) return EXIT_FAILURE;
    std::cout << "All P4 unit tests passed\n";
    return EXIT_SUCCESS;
}
