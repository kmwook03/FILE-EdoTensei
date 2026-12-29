#pragma once

#include "candidate_reader.hpp"
#include "format_carver.hpp"
#include "io.hpp"
#include "recovery.hpp"
#include "work_budget.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

struct ReassemblyLimits {
    bool enabled = true;
    uint64_t sectorSize = 512;
    uint64_t maximumAnchors = 200000;
    uint64_t maximumHypotheses = 10000;
    uint64_t maximumSplitProbesPerCandidate = 4096;
    uint64_t maximumRereadBytesPerCandidate = 64ULL * 1024 * 1024;
    std::chrono::milliseconds timeLimitPerCandidate{5000};
    std::chrono::milliseconds totalTimeLimit{0}; // zero uses automatic share of remaining global budget
    uint64_t maximumCheckpoints = 32;
};

struct ZipAnchorIndex {
    std::vector<uint64_t> locals;
    std::vector<uint64_t> directories;
    std::vector<uint64_t> ends;
    std::vector<uint64_t> zip64Ends;
    std::vector<uint64_t> zip64Locators;
    uint64_t totalRecorded = 0;
    bool truncated = false;

    void record(const std::string& patternId, uint64_t offset, uint64_t maximumAnchors);
    void finalize();
};

struct ReassemblyStats {
    uint64_t anchors = 0;
    uint64_t endsParsed = 0;
    uint64_t hypothesesTried = 0;
    uint64_t splitProbes = 0;
    uint64_t rereadBytes = 0;
    uint64_t recovered = 0;
    uint64_t unresolved = 0;
};

struct ReassembledCandidate {
    RecoveryCandidate candidate;
    ValidationResult validation;
};

struct ReassemblyUnresolved {
    RecoveryCandidate candidate;
    std::string stopReason;
    std::string detail;
};

struct ReassemblyOutcome {
    std::vector<ReassembledCandidate> recovered;
    std::vector<ReassemblyUnresolved> unresolved;
    std::string stopReason;
    std::string ioError;
    ReassemblyStats stats;
};

class ZipReassembler {
public:
    static ReassemblyOutcome reassemble(const ImageReader& image,
                                        const ZipAnchorIndex& anchors,
                                        const PhysicalCoverage& existingZipCoverage,
                                        const FormatCarver* zipCarver,
                                        const ZipLimits& zipLimits,
                                        const ReassemblyLimits& limits,
                                        WorkBudget* budget = nullptr);
};
