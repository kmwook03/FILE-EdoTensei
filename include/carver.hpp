#pragma once

#include "format_carver.hpp"
#include "io.hpp"
#include "report.hpp"
#include "searcher.hpp"
#include "zip_reassembler.hpp"

#include <cstdint>
#include <string>
#include <vector>

enum class RecoveryMode { Raw, Ntfs, Fat32, Exfat, Filesystem, Hybrid };

struct CarverOptions {
    std::string inputPath;
    std::string outputDirectory = ".";
    std::string reportPath;
    RecoveryMode mode = RecoveryMode::Hybrid;
    int minimumConfidence = 0;
    WorkLimits limits;
    ZipLimits zipLimits;
    ReassemblyLimits reassemblyLimits;
    std::vector<std::string> enabledFormats; // empty means all supported formats
};

class FileCarver {
public:
    explicit FileCarver(CarverOptions options, WorkBudget::Now now = WorkBudget::Clock::now);
    bool initialize();
    bool startCarving();
    const std::string& lastError() const { return lastError_; }
    const CarvingSummary& summary() const { return summary_; }
    const ReassemblyStats& reassemblyStats() const { return reassemblyStats_; }
    void cancel() { budget_.cancel(); }
    void setSignalFlag(const volatile std::sig_atomic_t* flag) { budget_.setSignalFlag(flag); }

private:
    bool scanRaw(std::vector<RecoveryCandidate>& candidates);
    bool processCandidates(std::vector<RecoveryCandidate>& candidates);

    CarverOptions options_;
    WorkBudget budget_;
    ImageReader image_;
    FormatRegistry registry_;
    Searcher scanner_;
    JsonlReport report_;
    CarvingSummary summary_;
    ZipAnchorIndex zipAnchors_;
    ReassemblyStats reassemblyStats_;
    std::string lastError_;
};
