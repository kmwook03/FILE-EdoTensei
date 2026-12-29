#include "carver.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>

namespace {
volatile std::sig_atomic_t gCancelRequested = 0;

void handleSignal(int) {
    gCancelRequested = 1;
}

void installSignalHandlers() {
    struct sigaction sa {};
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Do not set SA_RESTART so blocking reads wake up cleanly on cancellation.
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

void usage(const char* program) {
    std::cerr << "Usage: " << program << " [options] <disk_image_path>\n"
              << "Options:\n"
              << "  --output <directory>       Recovery destination (default: current directory)\n"
              << "  --report <path>            Write a JSON Lines recovery report\n"
              << "  --mode raw|ntfs|fat32|exfat|fs|hybrid Recovery source (default: hybrid)\n"
              << "  --formats <csv>            Comma-separated formats (jpeg,png,pdf,zip,docx,xlsx,pptx,hwpx)\n"
              << "  --min-confidence <0-100>   Filter low-confidence candidates\n"
              << "  --time-limit <seconds>    Whole-job deadline (default: 7200; 0 disables)\n"
              << "  --max-candidates <count>  Discovery cap (default: 100000)\n"
              << "  --max-matches <count>     Scanner match cap (default: 1000000)\n"
              << "  --zip-max-size <bytes>    ZIP archive cap (default: 64 GiB)\n"
              << "  --zip-max-entries <count> ZIP entry cap (default: 100000)\n"
              << "  --zip-max-directory <bytes> ZIP metadata cap (default: 64 MiB)\n"
              << "  --zip-max-uncompressed <bytes> ZIP expanded total cap (default: 128 GiB)\n"
              << "  --no-reassembly           Disable two-fragment raw ZIP reassembly\n"
              << "  --reassembly-max-anchors <count> Max ZIP anchors indexed (default: 200000)\n"
              << "  --reassembly-max-hypotheses <count> Max fragment pair hypotheses (default: 10000)\n"
              << "  --reassembly-max-probes <count> Max split probes per candidate (default: 4096)\n"
              << "  --reassembly-max-reread <bytes> Max re-read bytes per candidate (default: 64 MiB)\n"
              << "  --reassembly-candidate-time-ms <ms> Per-candidate time cap (default: 5000; 0 disables)\n"
              << "  --reassembly-time-limit <seconds> Reassembly phase cap (default: 0 = auto share)\n";
}

bool parseFormats(const std::string& csv, std::vector<std::string>& out, std::string& error) {
    static const std::set<std::string> supported = {
        "jpeg", "png", "pdf", "zip", "docx", "xlsx", "pptx", "hwpx"
    };
    if (csv.empty()) {
        error = "--formats requires at least one format";
        return false;
    }
    size_t pos = 0;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(',', pos);
        const size_t end = (comma == std::string::npos) ? csv.size() : comma;
        std::string token = csv.substr(pos, end - pos);
        for (char& c : token) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (token == "jpg") token = "jpeg";
        if (token.empty() || supported.find(token) == supported.end()) {
            error = "unknown format in --formats: " + token;
            return false;
        }
        if (std::find(out.begin(), out.end(), token) == out.end()) out.push_back(std::move(token));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return !out.empty();
}

bool parseArguments(int argc, char* argv[], CarverOptions& options, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto value = [&](const char* option) -> const char* {
            if (++i >= argc) { error = std::string("missing value for ") + option; return nullptr; }
            return argv[i];
        };
        if (argument == "--output") {
            const char* v = value("--output"); if (!v) return false; options.outputDirectory = v;
        } else if (argument == "--report") {
            const char* v = value("--report"); if (!v) return false; options.reportPath = v;
        } else if (argument == "--formats") {
            const char* v = value("--formats"); if (!v) return false;
            if (!parseFormats(v, options.enabledFormats, error)) return false;
        } else if (argument == "--mode") {
            const char* v = value("--mode"); if (!v) return false;
            const std::string mode = v;
            if (mode == "raw") options.mode = RecoveryMode::Raw;
            else if (mode == "ntfs") options.mode = RecoveryMode::Ntfs;
            else if (mode == "fat32") options.mode = RecoveryMode::Fat32;
            else if (mode == "exfat") options.mode = RecoveryMode::Exfat;
            else if (mode == "fs") options.mode = RecoveryMode::Filesystem;
            else if (mode == "hybrid") options.mode = RecoveryMode::Hybrid;
            else { error = "invalid mode: " + mode; return false; }
        } else if (argument == "--min-confidence") {
            const char* v = value("--min-confidence"); if (!v) return false;
            char* end = nullptr;
            errno = 0;
            const long parsed = std::strtol(v, &end, 10);
            if (errno != 0 || end == v || *end != '\0' || parsed < 0 || parsed > 100) {
                error = "minimum confidence must be an integer from 0 to 100"; return false;
            }
            options.minimumConfidence = static_cast<int>(parsed);
        } else if (argument == "--no-reassembly") {
            options.reassemblyLimits.enabled = false;
        } else if (argument == "--time-limit" || argument == "--max-candidates" || argument == "--max-matches" ||
                   argument == "--zip-max-size" || argument == "--zip-max-entries" ||
                   argument == "--zip-max-directory" || argument == "--zip-max-uncompressed" ||
                   argument == "--reassembly-max-anchors" || argument == "--reassembly-max-hypotheses" ||
                   argument == "--reassembly-max-probes" || argument == "--reassembly-max-reread" ||
                   argument == "--reassembly-candidate-time-ms" || argument == "--reassembly-time-limit") {
            const char* v = value(argument.c_str()); if (!v) return false;
            const std::string text(v);
            uint64_t number = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
                error = argument + " requires an unsigned integer"; return false;
            }
            if (argument == "--time-limit") {
                const auto maximum = std::chrono::milliseconds::max().count() / 1000;
                if (number > static_cast<uint64_t>(maximum)) { error = "time limit is too large"; return false; }
                options.limits.timeLimit = std::chrono::milliseconds(number * 1000);
            } else if (argument == "--reassembly-time-limit") {
                const auto maximum = std::chrono::milliseconds::max().count() / 1000;
                if (number > static_cast<uint64_t>(maximum)) { error = "reassembly time limit is too large"; return false; }
                options.reassemblyLimits.totalTimeLimit = std::chrono::milliseconds(number * 1000);
            } else if (argument == "--max-candidates") options.limits.maximumCandidates = number;
            else if (argument == "--max-matches") options.limits.maximumMatches = number;
            else if (argument == "--zip-max-size") options.zipLimits.maximumArchiveSize = number;
            else if (argument == "--zip-max-entries") options.zipLimits.maximumEntries = number;
            else if (argument == "--zip-max-directory") options.zipLimits.maximumDirectorySize = number;
            else if (argument == "--zip-max-uncompressed") options.zipLimits.maximumUncompressedSize = number;
            else if (argument == "--reassembly-max-anchors") options.reassemblyLimits.maximumAnchors = number;
            else if (argument == "--reassembly-max-hypotheses") options.reassemblyLimits.maximumHypotheses = number;
            else if (argument == "--reassembly-max-probes") options.reassemblyLimits.maximumSplitProbesPerCandidate = number;
            else if (argument == "--reassembly-max-reread") options.reassemblyLimits.maximumRereadBytesPerCandidate = number;
            else {
                const auto maximum = std::chrono::milliseconds::max().count();
                if (number > static_cast<uint64_t>(maximum)) { error = "candidate time limit is too large"; return false; }
                options.reassemblyLimits.timeLimitPerCandidate = std::chrono::milliseconds(number);
            }
        } else if (argument == "--help" || argument == "-h") {
            usage(argv[0]); std::exit(0);
        } else if (!argument.empty() && argument[0] == '-') {
            error = "unknown option: " + argument; return false;
        } else if (options.inputPath.empty()) options.inputPath = argument;
        else { error = "more than one input path was provided"; return false; }
    }
    if (options.inputPath.empty()) { error = "an input path is required"; return false; }
    return true;
}
} // namespace

int main(int argc, char* argv[]) {
    CarverOptions options;
    std::string error;
    if (!parseArguments(argc, argv, options, error)) {
        std::cerr << "Error: " << error << '\n';
        usage(argv[0]);
        return 2;
    }
    gCancelRequested = 0;
    installSignalHandlers();
    std::cout << "[*] Initializing FILEEdo for: " << options.inputPath << '\n';
    FileCarver carver(std::move(options));
    carver.setSignalFlag(&gCancelRequested);
    if (!carver.initialize()) {
        std::cerr << "Error: " << carver.lastError() << '\n';
        return 1;
    }
    if (!carver.startCarving()) {
        std::cerr << (carver.summary().errors ? "Error: " : "Incomplete: ") << carver.lastError() << '\n';
        return carver.summary().errors ? 1 : 3;
    }
    const auto& summary = carver.summary();
    std::cout << "[*] Complete: " << summary.accepted << " accepted, "
              << summary.rejected << " rejected, " << summary.errors << " errors\n";
    return 0;
}
