#pragma once

#include "candidate_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct ZipEntryInfo {
    std::string name;
    uint64_t dataOffset = 0;
    uint64_t packedSize = 0;
    uint64_t unpackedSize = 0;
    uint16_t method = 0;
    size_t index = 0;
};

struct ZipClassification {
    std::string formatId = "zip";
    std::string detail;
    std::vector<std::string> warnings;
};

ZipClassification classifyZipPackage(const CandidateReader& reader,
                                     const std::vector<ZipEntryInfo>& entries);
