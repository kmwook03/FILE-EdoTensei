#pragma once

#include "io.hpp"
#include "recovery.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class FormatRegistry;

class Fat32Reader {
public:
    bool detectVolumeAt(const ImageReader& image, uint64_t volumeOffset, uint64_t volumeLength,
                        std::string& error);
    std::vector<RecoveryCandidate> findCandidates(const ImageReader& image,
                                                  const FormatRegistry& registry,
                                                  std::string& error,
                                                  WorkBudget* budget = nullptr) const;

    static bool followClusterChain(const std::function<bool(uint32_t, uint32_t&)>& readFat,
                                   uint32_t firstCluster, uint32_t maxCluster,
                                   uint64_t neededClusters, std::vector<uint32_t>& chain,
                                   std::string& error);

    bool detected() const { return detected_; }
    uint32_t clusterSize() const { return clusterSize_; }
    uint32_t clusterCount() const { return clusterCount_; }
    uint32_t rootCluster() const { return rootCluster_; }

private:
    bool readFatEntry(const ImageReader& image, uint32_t cluster, uint32_t& value) const;
    bool clusterToOffset(uint32_t cluster, uint64_t& offset) const;

    uint64_t volumeOffset_ = 0;
    uint64_t volumeLength_ = 0;
    uint64_t fatOffset_ = 0;
    uint64_t fatBytes_ = 0;
    uint64_t dataOffset_ = 0;
    uint32_t bytesPerSector_ = 0;
    uint32_t sectorsPerCluster_ = 0;
    uint32_t clusterSize_ = 0;
    uint32_t clusterCount_ = 0;
    uint32_t rootCluster_ = 0;
    bool detected_ = false;
};

class ExfatReader {
public:
    bool detectVolumeAt(const ImageReader& image, uint64_t volumeOffset, uint64_t volumeLength,
                        std::string& error);
    std::vector<RecoveryCandidate> findCandidates(const ImageReader& image,
                                                  const FormatRegistry& registry,
                                                  std::string& error,
                                                  WorkBudget* budget = nullptr) const;

    static uint32_t bootChecksum(const uint8_t* elevenSectors, size_t bytesPerSector);
    static uint16_t entrySetChecksum(const uint8_t* entries, size_t entryCount, bool restoreInUse);
    static bool followFatChain(const std::function<bool(uint32_t, uint32_t&)>& readFat,
                               uint32_t firstCluster, uint32_t maxCluster,
                               uint64_t neededClusters, std::vector<uint32_t>& chain,
                               std::string& error);

    bool detected() const { return detected_; }
    bool usedBackupBoot() const { return usedBackupBoot_; }
    uint32_t clusterSize() const { return clusterSize_; }
    uint32_t clusterCount() const { return clusterCount_; }
    uint32_t rootCluster() const { return rootCluster_; }

private:
    bool parseBootRegion(const ImageReader& image, uint64_t regionOffset,
                         uint64_t volumeOffset, uint64_t volumeLength, std::string& error);
    bool readFatEntry(const ImageReader& image, uint32_t cluster, uint32_t& value) const;
    bool clusterToOffset(uint32_t cluster, uint64_t& offset) const;

    uint64_t volumeOffset_ = 0;
    uint64_t volumeLength_ = 0;
    uint64_t fatOffset_ = 0;
    uint64_t fatBytes_ = 0;
    uint64_t clusterHeapOffset_ = 0;
    uint32_t bytesPerSector_ = 0;
    uint32_t clusterSize_ = 0;
    uint32_t clusterCount_ = 0;
    uint32_t rootCluster_ = 0;
    bool usedBackupBoot_ = false;
    bool detected_ = false;
};
