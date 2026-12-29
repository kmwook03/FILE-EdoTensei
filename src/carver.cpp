#include "carver.hpp"

#include "disk_io.hpp"
#include "fs_readers.hpp"
#include "volume.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <numeric>
#include <tuple>
#include <utility>

namespace {
bool formatInList(const std::vector<std::string>& list, const std::string& id) {
    return std::find(list.begin(), list.end(), id) != list.end();
}

bool wantsRawFormat(const std::vector<std::string>& enabled, const std::string& rawFormatId) {
    if (enabled.empty()) return true;
    if (rawFormatId == "zip") {
        return formatInList(enabled, "zip") || formatInList(enabled, "docx") ||
               formatInList(enabled, "xlsx") || formatInList(enabled, "pptx") ||
               formatInList(enabled, "hwpx");
    }
    return formatInList(enabled, rawFormatId);
}

bool wantsOutputFormat(const std::vector<std::string>& enabled, const std::string& finalFormatId) {
    return enabled.empty() || formatInList(enabled, finalFormatId);
}
} // namespace

FileCarver::FileCarver(CarverOptions options, WorkBudget::Now now)
    : options_(std::move(options)), budget_(options_.limits, std::move(now)), registry_(options_.zipLimits) {}

bool FileCarver::initialize() {
    std::error_code fsError;
    if (std::filesystem::is_directory(options_.inputPath, fsError)) {
        lastError_ = "input path is a directory";
        return false;
    }
    if (!image_.open(options_.inputPath, lastError_)) return false;
    scanner_.build(registry_.descriptors());

    if (!options_.outputDirectory.empty()) {
        fsError.clear();
        if (std::filesystem::equivalent(options_.inputPath, options_.outputDirectory, fsError)) {
            lastError_ = "output path refers to the input";
            return false;
        }
        fsError.clear();
        if (std::filesystem::exists(options_.outputDirectory, fsError) &&
            !std::filesystem::is_directory(options_.outputDirectory, fsError)) {
            lastError_ = "output path exists and is not a directory";
            return false;
        }
    }
    if (!options_.reportPath.empty()) {
        fsError.clear();
        if (std::filesystem::is_directory(options_.reportPath, fsError)) {
            lastError_ = "report path is a directory";
            return false;
        }
        fsError.clear();
        if (std::filesystem::equivalent(options_.inputPath, options_.reportPath, fsError)) {
            lastError_ = "report path refers to the input";
            return false;
        }
        if (!report_.open(options_.reportPath, options_.inputPath, image_.size(), lastError_)) return false;
    }
    return true;
}

bool FileCarver::scanRaw(std::vector<RecoveryCandidate>& candidates) {
    constexpr size_t bufferSize = 4 * 1024 * 1024;
    std::vector<uint8_t> buffer(bufferSize);
    uint64_t position = 0;
    summary_.rawScanPerformed = true;
    zipAnchors_ = {};
    scanner_.reset();
    const bool wantZip = wantsRawFormat(options_.enabledFormats, "zip");
    while (position < image_.size() && budget_.discoveryAllowed()) {
        const size_t wanted = static_cast<size_t>(std::min<uint64_t>(bufferSize, image_.size() - position));
        size_t got = 0;
        if (!image_.read(position, buffer.data(), wanted, got, lastError_)) return false;
        if (got == 0) { lastError_ = "input ended before its reported size"; return false; }
        size_t processed = 0;
        const auto matches = scanner_.feed(buffer.data(), got, position, &budget_, &processed);
        position += processed;
        summary_.rawScannedBytes = position;
        for (const auto& match : matches) {
            if (!budget_.check()) break;
            if (wantZip && options_.reassemblyLimits.enabled && match.metadata.patternId.rfind("zip.", 0) == 0) {
                zipAnchors_.record(match.metadata.patternId, match.offset, options_.reassemblyLimits.maximumAnchors);
            }
            if (match.metadata.kind != PatternKind::Header) continue;
            const FormatCarver* carver = registry_.byIndex(match.metadata.formatIndex);
            if (!carver || !wantsRawFormat(options_.enabledFormats, carver->descriptor().id)) continue;
            RecoveryCandidate candidate;
            if (carver->detect(match, candidate)) {
                if (!budget_.claimCandidate()) break;
                candidates.push_back(std::move(candidate));
            }
        }
        if (processed != got) break;
    }
    zipAnchors_.finalize();
    summary_.rawScanComplete = position == image_.size() && budget_.discoveryAllowed();
    return true;
}

bool FileCarver::processCandidates(std::vector<RecoveryCandidate>& candidates) {
    auto key = [](const RecoveryCandidate& c) {
        return std::tie(c.startOffset, c.formatId, c.method, c.logicalSize, c.extents, c.residentData);
    };
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const RecoveryCandidate& c) {
        return !wantsRawFormat(options_.enabledFormats, c.formatId);
    }), candidates.end());
    std::sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) { return key(a) < key(b); });
    candidates.erase(std::unique(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
        return key(a) == key(b);
    }), candidates.end());

    struct Evaluated {
        const FormatCarver* carver = nullptr;
        ValidationResult validation;
        std::vector<Extent> extents;
        int score = 0;
        bool suppressed = false;
    };
    std::vector<Evaluated> evaluated(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i) {
        auto& item = evaluated[i];
        if (!budget_.check()) {
            item.validation.state = ValidationState::NotValidated;
            item.validation.stopReason = toString(budget_.stopReason());
            continue;
        }
        item.carver = registry_.byId(candidates[i].formatId);
        if (!item.carver) { item.validation.diagnostics.push_back("unknown format"); continue; }
        item.validation = item.carver->validate(image_, candidates[i], &budget_);
        if (!item.validation.stopReason.empty() && summary_.stopReason.empty())
            summary_.stopReason = item.validation.stopReason;
        if (item.validation.stopReason == "io_error") {
            ++summary_.errors;
            lastError_ = item.validation.diagnostics.empty() ? "input read failed" : item.validation.diagnostics.back();
        }
        item.score = item.carver->score(candidates[i], item.validation);
        if (item.validation.validatedLength > 0) {
            CandidateReader reader(image_, candidates[i], &budget_);
            std::string error;
            if (!reader.physicalExtents(0, item.validation.validatedLength, item.extents, error)) {
                if (!budget_.check()) item.validation.stopReason = toString(budget_.stopReason());
                else {
                    item.validation.state = ValidationState::Invalid;
                    item.validation.validatedLength = 0;
                    item.validation.diagnostics.push_back(error);
                }
            }
        }
    }

    // Stronger candidates claim their actual ranges; fragment gaps remain available.
    std::vector<size_t> order(evaluated.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (evaluated[a].score != evaluated[b].score) return evaluated[a].score > evaluated[b].score;
        const bool aMetadata = candidates[a].method != RecoveryMethod::RawContiguous &&
                               candidates[a].method != RecoveryMethod::RawReassembled;
        const bool bMetadata = candidates[b].method != RecoveryMethod::RawContiguous &&
                               candidates[b].method != RecoveryMethod::RawReassembled;
        return aMetadata && !bMetadata;
    });
    std::map<std::string, PhysicalCoverage> coverage;
    for (size_t index : order) {
        if (!budget_.check()) break;
        auto& item = evaluated[index];
        if (item.validation.state != ValidationState::Valid) continue;
        auto& occupied = coverage[candidates[index].formatId];
        if (occupied.overlaps(item.extents)) item.suppressed = true;
        else if (!occupied.add(item.extents)) {
            item.validation.state = ValidationState::Invalid;
            item.validation.diagnostics.push_back("physical extent overflow");
        }
    }

    auto publishRange = [&](size_t startIdx, size_t endIdx) -> bool {
        for (size_t i = startIdx; i < endIdx; ++i) {
            auto& item = evaluated[i];
            RecoveryResult result = makeRecoveryResult(candidates[i], item.validation, item.score);
            if (item.validation.validatedLength > 0) {
                result.candidate.extents = item.extents;
                result.candidate.logicalSize = item.validation.validatedLength;
            }
            if (item.suppressed) result.warnings.push_back("suppressed by stronger overlapping candidate");
            const bool formatWanted = wantsOutputFormat(options_.enabledFormats, result.candidate.formatId);
            if (!formatWanted) result.warnings.push_back("filtered out by --formats");
            const bool eligible = (item.validation.state == ValidationState::Valid ||
                                   item.validation.state == ValidationState::Truncated) &&
                                  item.score >= options_.minimumConfidence && !item.suppressed && formatWanted;
            if (!result.skipped && eligible) {
                std::string error;
                if (!item.carver->recover(image_, candidates[i], item.validation,
                                         options_.outputDirectory, result, error, &budget_)) {
                    if (!budget_.check()) {
                        result.skipped = true;
                        result.stopReason = toString(budget_.stopReason());
                    } else {
                        result.warnings.push_back(error);
                        lastError_ = error;
                        ++summary_.errors;
                    }
                } else {
                    result.accepted = true;
                    ++summary_.accepted;
                    summary_.outputBytes += result.byteCount;
                    std::cout << "[Saved] " << result.outputPath << " (confidence " << result.confidence << ")\n";
                }
            }
            if (result.skipped) ++summary_.skipped;
            if (!result.accepted) ++summary_.rejected;
            if (!report_.writeResult(result, lastError_)) return false;
        }
        return true;
    };

    // Publish validated contiguous and metadata candidates first so reassembly cannot starve them.
    const size_t initialCount = evaluated.size();
    if (!publishRange(0, initialCount)) return false;

    if (summary_.rawScanPerformed && options_.reassemblyLimits.enabled &&
        wantsRawFormat(options_.enabledFormats, "zip") && budget_.check()) {
        const FormatCarver* zipCarver = registry_.byId("zip");
        ReassemblyLimits phaseLimits = options_.reassemblyLimits;
        if (phaseLimits.totalTimeLimit.count() == 0 && options_.limits.timeLimit.count() > 0) {
            const auto remaining = budget_.remainingMilliseconds();
            const auto reserve = std::min(remaining / 5, std::chrono::milliseconds(300000));
            if (remaining > reserve) phaseLimits.totalTimeLimit = remaining - reserve;
            else phaseLimits.totalTimeLimit = std::chrono::milliseconds(1);
        }
        auto outcome = ZipReassembler::reassemble(image_, zipAnchors_, coverage["zip"], zipCarver,
                                                  options_.zipLimits, phaseLimits, &budget_);
        reassemblyStats_ = outcome.stats;
        if (!outcome.ioError.empty()) {
            ++summary_.errors;
            if (lastError_.empty()) lastError_ = outcome.ioError;
            if (summary_.stopReason.empty()) summary_.stopReason = "io_error";
        }
        if (!outcome.stopReason.empty() && summary_.stopReason.empty()) {
            summary_.stopReason = outcome.stopReason;
        }
        auto& zipCoverage = coverage["zip"];
        for (auto& found : outcome.recovered) {
            Evaluated item;
            item.carver = zipCarver;
            item.validation = std::move(found.validation);
            item.extents = found.candidate.extents;
            item.score = zipCarver ? zipCarver->score(found.candidate, item.validation) : 0;
            if (zipCoverage.overlaps(item.extents)) {
                item.suppressed = true;
            } else if (!zipCoverage.add(item.extents)) {
                item.validation.state = ValidationState::Invalid;
                item.validation.diagnostics.push_back("physical extent overflow");
            }
            candidates.push_back(std::move(found.candidate));
            evaluated.push_back(std::move(item));
        }
        for (auto& pending : outcome.unresolved) {
            Evaluated item;
            item.carver = zipCarver;
            item.validation.state = ValidationState::NotValidated;
            item.validation.stopReason = pending.stopReason;
            item.validation.diagnostics.push_back(pending.detail);
            if (!pending.stopReason.empty() && summary_.stopReason.empty()) {
                summary_.stopReason = pending.stopReason;
            }
            candidates.push_back(std::move(pending.candidate));
            evaluated.push_back(std::move(item));
        }
        if (!publishRange(initialCount, evaluated.size())) return false;
    }
    return true;
}

bool FileCarver::startCarving() {
    budget_.reset();
    summary_ = {};
    zipAnchors_ = {};
    reassemblyStats_ = {};
    lastError_.clear();
    image_.setBudget(&budget_);
    std::vector<RecoveryCandidate> candidates;
    bool discoveryOk = true;
    const bool runMetadata = options_.mode != RecoveryMode::Raw;
    const bool runRaw = options_.mode == RecoveryMode::Raw || options_.mode == RecoveryMode::Hybrid;
    if (runMetadata && budget_.discoveryAllowed()) {
        const bool wantNtfs = options_.mode == RecoveryMode::Ntfs ||
                              options_.mode == RecoveryMode::Filesystem ||
                              options_.mode == RecoveryMode::Hybrid;
        const bool wantFat32 = options_.mode == RecoveryMode::Fat32 ||
                               options_.mode == RecoveryMode::Filesystem ||
                               options_.mode == RecoveryMode::Hybrid;
        const bool wantExfat = options_.mode == RecoveryMode::Exfat ||
                               options_.mode == RecoveryMode::Filesystem ||
                               options_.mode == RecoveryMode::Hybrid;

        std::string volumeWarning;
        const auto slices = VolumeScanner::discover(image_, volumeWarning);
        bool ntfsDetected = false;
        bool fat32Detected = false;
        bool exfatDetected = false;
        std::string lastFsError;

        NTFSReader ntfs;
        bool ntfsOpened = false;
        if (wantNtfs) {
            ntfsOpened = ntfs.openImage(options_.inputPath, lastFsError, &budget_);
        }

        for (const auto& slice : slices) {
            if (!budget_.discoveryAllowed()) break;
            if (wantNtfs && ntfsOpened) {
                std::string err;
                if (ntfs.detectVolumeAt(slice.offset, slice.length, err)) {
                    ntfsDetected = true;
                    auto found = ntfs.findDeletedFiles(err, registry_);
                    candidates.insert(candidates.end(), std::make_move_iterator(found.begin()),
                                      std::make_move_iterator(found.end()));
                    if (!err.empty() && budget_.check()) { lastError_ = err; discoveryOk = false; }
                    continue;
                }
                if (!err.empty()) lastFsError = err;
            }
            if (wantExfat) {
                ExfatReader exfat;
                std::string err;
                if (exfat.detectVolumeAt(image_, slice.offset, slice.length, err)) {
                    exfatDetected = true;
                    auto found = exfat.findCandidates(image_, registry_, err, &budget_);
                    candidates.insert(candidates.end(), std::make_move_iterator(found.begin()),
                                      std::make_move_iterator(found.end()));
                    if (!err.empty() && budget_.check()) { lastError_ = err; discoveryOk = false; }
                    continue;
                }
                if (!err.empty()) lastFsError = err;
            }
            if (wantFat32) {
                Fat32Reader fat32;
                std::string err;
                if (fat32.detectVolumeAt(image_, slice.offset, slice.length, err)) {
                    fat32Detected = true;
                    auto found = fat32.findCandidates(image_, registry_, err, &budget_);
                    candidates.insert(candidates.end(), std::make_move_iterator(found.begin()),
                                      std::make_move_iterator(found.end()));
                    if (!err.empty() && budget_.check()) { lastError_ = err; discoveryOk = false; }
                    continue;
                }
                if (!err.empty()) lastFsError = err;
            }
        }

        if (budget_.check()) {
            if (options_.mode == RecoveryMode::Ntfs && !ntfsDetected) {
                lastError_ = lastFsError.empty() ? "no supported NTFS volume found" : lastFsError;
                discoveryOk = false;
            } else if (options_.mode == RecoveryMode::Fat32 && !fat32Detected) {
                lastError_ = lastFsError.empty() ? "no supported FAT32 volume found" : lastFsError;
                discoveryOk = false;
            } else if (options_.mode == RecoveryMode::Exfat && !exfatDetected) {
                lastError_ = lastFsError.empty() ? "no supported exFAT volume found" : lastFsError;
                discoveryOk = false;
            } else if (options_.mode == RecoveryMode::Filesystem &&
                       !ntfsDetected && !fat32Detected && !exfatDetected) {
                lastError_ = !volumeWarning.empty() ? volumeWarning
                             : (lastFsError.empty() ? "no supported filesystem volume found" : lastFsError);
                discoveryOk = false;
            }
        }
    }
    if (runRaw && budget_.discoveryAllowed() && !scanRaw(candidates) && budget_.check())
        discoveryOk = false;
    if (!discoveryOk) ++summary_.errors;
    if (!processCandidates(candidates)) ++summary_.errors;
    budget_.check();
    summary_.discovered = budget_.candidateCount();
    summary_.matches = budget_.matchCount();
    summary_.elapsedMilliseconds = budget_.elapsedMilliseconds();
    summary_.reassemblyAnchors = reassemblyStats_.anchors;
    summary_.reassemblyHypotheses = reassemblyStats_.hypothesesTried;
    summary_.reassemblyProbes = reassemblyStats_.splitProbes;
    summary_.reassemblyRereadBytes = reassemblyStats_.rereadBytes;
    summary_.reassemblyRecovered = reassemblyStats_.recovered;
    summary_.reassemblyUnresolved = reassemblyStats_.unresolved;
    if (budget_.stopReason() != StopReason::None) summary_.stopReason = toString(budget_.stopReason());
    if (summary_.errors != 0 && summary_.stopReason.empty()) summary_.stopReason = "io_error";
    summary_.complete = summary_.errors == 0 && summary_.stopReason.empty();
    if (!summary_.complete && lastError_.empty()) lastError_ = summary_.stopReason;
    std::string reportError;
    if (!report_.writeSummary(summary_, reportError)) {
        lastError_ = reportError;
        summary_.complete = false;
        ++summary_.errors;
        return false;
    }
    return summary_.complete;
}
