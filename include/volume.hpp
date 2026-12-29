#pragma once

#include "io.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct VolumeSlice {
    uint64_t offset = 0;
    uint64_t length = 0;
    std::string scheme; // "direct", "mbr", "gpt"
    uint32_t partitionIndex = 0;
};

class VolumeScanner {
public:
    static std::vector<VolumeSlice> discover(const ImageReader& image, std::string& warning);
    static bool parseGpt(const ImageReader& image, std::vector<VolumeSlice>& slices, std::string& warning);
    static bool parseMbr(const ImageReader& image, std::vector<VolumeSlice>& slices, std::string& warning);
};
