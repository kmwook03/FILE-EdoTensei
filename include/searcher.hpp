#pragma once

#include "signature.hpp"
#include "work_budget.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct PatternMetadata {
    size_t formatIndex;
    std::string patternId;
    PatternKind kind;
    size_t length;
};

struct SearchMatch {
    uint64_t offset;
    PatternMetadata metadata;
};

class Searcher {
public:
    void build(const std::vector<FormatDescriptor>& formats);
    void reset();
    std::vector<SearchMatch> feed(const uint8_t* data, size_t size, uint64_t absoluteOffset,
                                  WorkBudget* budget = nullptr, size_t* bytesProcessed = nullptr);

private:
    std::vector<uint16_t> transitions16_; // bit 15 indicates outputs_[state] is non-empty
    std::vector<uint32_t> transitions32_; // fallback when state count > 32767 (bit 31 = hasOutput)
    std::vector<std::vector<PatternMetadata>> outputs_;
    bool use16_ = false;
    size_t state_ = 0;
    uint64_t nextOffset_ = 0;
    bool streaming_ = false;
};
