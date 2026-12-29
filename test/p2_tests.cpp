#include "carver.hpp"
#include "zip_reassembler.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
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
        char pattern[] = "/tmp/fileedo-p2-unit-XXXXXX";
        const char* directory = mkdtemp(pattern);
        if (!directory) throw std::runtime_error("cannot create temporary directory");
        path = directory;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

void put(std::vector<uint8_t>& bytes, size_t at, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
}

void writeBytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("cannot write fixture");
}

std::vector<uint8_t> readBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::vector<uint8_t> deflateRaw(const std::vector<uint8_t>& input) {
    z_stream st{};
    if (deflateInit2(&st, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
    std::vector<uint8_t> output(deflateBound(&st, static_cast<uLong>(input.size())) + 64);
    st.next_in = const_cast<Bytef*>(input.data());
    st.avail_in = static_cast<uInt>(input.size());
    st.next_out = output.data();
    st.avail_out = static_cast<uInt>(output.size());
    const int rc = deflate(&st, Z_FINISH);
    const size_t total = output.size() - st.avail_out;
    deflateEnd(&st);
    if (rc != Z_STREAM_END) throw std::runtime_error("deflate failed");
    output.resize(total);
    return output;
}

std::vector<uint8_t> makeSingleEntryZip(const std::string& name, const std::vector<uint8_t>& payload, uint16_t method) {
    const uint32_t crc = static_cast<uint32_t>(crc32(0, payload.data(), static_cast<uInt>(payload.size())));
    const std::vector<uint8_t> packed = (method == 8) ? deflateRaw(payload) : payload;
    const uint16_t version = (method == 8) ? 20 : 10;
    std::vector<uint8_t> bytes(30, 0);
    put(bytes, 0, 0x04034b50, 4);
    put(bytes, 4, version, 2);
    put(bytes, 8, method, 2);
    put(bytes, 14, crc, 4);
    put(bytes, 18, packed.size(), 4);
    put(bytes, 22, payload.size(), 4);
    put(bytes, 26, name.size(), 2);
    bytes.insert(bytes.end(), name.begin(), name.end());
    bytes.insert(bytes.end(), packed.begin(), packed.end());
    const size_t cdOffset = bytes.size();
    bytes.resize(bytes.size() + 46, 0);
    put(bytes, cdOffset, 0x02014b50, 4);
    put(bytes, cdOffset + 4, version, 2);
    put(bytes, cdOffset + 6, version, 2);
    put(bytes, cdOffset + 10, method, 2);
    put(bytes, cdOffset + 16, crc, 4);
    put(bytes, cdOffset + 20, packed.size(), 4);
    put(bytes, cdOffset + 24, payload.size(), 4);
    put(bytes, cdOffset + 28, name.size(), 2);
    bytes.insert(bytes.end(), name.begin(), name.end());
    const size_t cdSize = bytes.size() - cdOffset;
    const size_t eocdOffset = bytes.size();
    bytes.resize(bytes.size() + 22, 0);
    put(bytes, eocdOffset, 0x06054b50, 4);
    put(bytes, eocdOffset + 8, 1, 2);
    put(bytes, eocdOffset + 10, 1, 2);
    put(bytes, eocdOffset + 12, cdSize, 4);
    put(bytes, eocdOffset + 16, cdOffset, 4);
    return bytes;
}

std::vector<uint8_t> makeCompressiblePayload(size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> out(size);
    for (size_t i = 0; i < size; ++i) {
        // Mix repeated and pseudo-random bytes so Deflate produces a sizable multi-block stream.
        out[i] = (i % 7 == 0) ? static_cast<uint8_t>(rng() & 0xffU)
                              : static_cast<uint8_t>('A' + ((i * 13 + seed) % 26));
    }
    return out;
}

void anchorIndexTests() {
    ZipAnchorIndex index;
    index.record("zip.local", 200, 4);
    index.record("zip.local", 100, 4);
    index.record("zip.end", 300, 4);
    index.record("zip.directory", 250, 4);
    index.record("jpeg.soi", 50, 4); // ignored
    expect(!index.truncated && index.totalRecorded == 4, "anchor index ignores non-zip patterns and tracks cap");
    index.record("zip.local", 400, 4);
    expect(index.truncated && index.totalRecorded == 4, "anchor index records truncation once cap is hit");
    index.record("zip.local", 100, 10); // duplicate after raising cap
    index.finalize();
    expect(index.locals == std::vector<uint64_t>({100, 200}) &&
           index.directories == std::vector<uint64_t>({250}) &&
           index.ends == std::vector<uint64_t>({300}),
           "anchor index sorts and deduplicates anchors");
}

void reassemblyDirectTests() {
    TemporaryDirectory tmp;
    const auto payload = makeCompressiblePayload(600 * 1024, 42);
    const auto deflateZip = makeSingleEntryZip("deflated.dat", payload, 8);
    expect(deflateZip.size() > 150 * 1024, "deflate test archive is large enough for mid-stream split");

    // Split inside the Deflate compressed stream at a 512-byte sector boundary.
    const size_t split = 96 * 1024;
    expect(split < deflateZip.size() - 2048, "split lies strictly inside compressed payload");

    // Forward layout: [4096 padding][Frag1][8192 garbage][Frag2][4096 padding]
    std::vector<uint8_t> imageBytes(4096, 0x55);
    const uint64_t p1 = imageBytes.size();
    imageBytes.insert(imageBytes.end(), deflateZip.begin(), deflateZip.begin() + static_cast<std::ptrdiff_t>(split));
    for (size_t i = 0; i < 8192; ++i) imageBytes.push_back(static_cast<uint8_t>((i * 37 + 11) & 0xffU));
    const uint64_t p2 = imageBytes.size();
    imageBytes.insert(imageBytes.end(), deflateZip.begin() + static_cast<std::ptrdiff_t>(split), deflateZip.end());
    imageBytes.insert(imageBytes.end(), 4096, 0xaa);

    const auto imgPath = tmp.path / "deflate-forward.img";
    writeBytes(imgPath, imageBytes);

    CarverOptions options;
    options.inputPath = imgPath.string();
    options.outputDirectory = (tmp.path / "out-fwd").string();
    options.mode = RecoveryMode::Raw;
    FileCarver carver(options);
    expect(carver.initialize() && carver.startCarving(), "forward deflate split recovers cleanly");
    expect(carver.summary().accepted == 1 && carver.summary().errors == 0 && carver.summary().complete,
           "forward deflate split summary is complete with 1 accepted file");
    const uint64_t totalSectors = deflateZip.size() / 512;
    expect(carver.reassemblyStats().recovered == 1 && carver.reassemblyStats().splitProbes < totalSectors,
           "deflate k_fail backwards search probes fewer sectors than full archive (" +
           std::to_string(carver.reassemblyStats().splitProbes) + " / " + std::to_string(totalSectors) + ")");
    const auto outFile = fs::path(options.outputDirectory) / ("recovered_" + std::to_string(p1) + ".zip");
    expect(fs::exists(outFile) && readBytes(outFile) == deflateZip,
           "forward deflate split output matches original byte-for-byte");

    // Reverse layout: [2048 padding][Frag2][4096 garbage][Frag1][2048 padding]
    std::vector<uint8_t> revBytes(2048, 0x33);
    const uint64_t revP2 = revBytes.size();
    revBytes.insert(revBytes.end(), deflateZip.begin() + static_cast<std::ptrdiff_t>(split), deflateZip.end());
    for (size_t i = 0; i < 4096; ++i) revBytes.push_back(static_cast<uint8_t>((i * 17 + 3) & 0xffU));
    const uint64_t revP1 = revBytes.size();
    revBytes.insert(revBytes.end(), deflateZip.begin(), deflateZip.begin() + static_cast<std::ptrdiff_t>(split));
    revBytes.insert(revBytes.end(), 2048, 0x77);
    (void)revP2;

    const auto revPath = tmp.path / "deflate-reverse.img";
    writeBytes(revPath, revBytes);
    options.inputPath = revPath.string();
    options.outputDirectory = (tmp.path / "out-rev").string();
    FileCarver revCarver(options);
    expect(revCarver.initialize() && revCarver.startCarving(), "reverse deflate split recovers cleanly");
    const auto revOut = fs::path(options.outputDirectory) / ("recovered_" + std::to_string(revP1) + ".zip");
    expect(revCarver.summary().accepted == 1 && readBytes(revOut) == deflateZip,
           "reverse deflate split output matches original byte-for-byte");
    (void)p2;
}

void budgetIsolationTests() {
    TemporaryDirectory tmp;
    // Build one CORRUPT two-fragment Deflate candidate (forces probing until per-candidate limit)
    // followed by one VALID two-fragment Store candidate in the same image.
    const auto hardPayload = makeCompressiblePayload(400 * 1024, 99);
    auto corruptZip = makeSingleEntryZip("hard.bin", hardPayload, 8);
    // Flip a byte deep inside Fragment 2 so no split point can succeed.
    const size_t hardSplit = 64 * 1024;
    corruptZip[hardSplit + 1024] ^= 0x80;

    const auto goodPayload = makeCompressiblePayload(64 * 1024, 7);
    const auto goodZip = makeSingleEntryZip("good.bin", goodPayload, 0);
    const size_t goodSplit = 32 * 1024;

    std::vector<uint8_t> imageBytes(4096, 0);
    const uint64_t hardP1 = imageBytes.size();
    imageBytes.insert(imageBytes.end(), corruptZip.begin(), corruptZip.begin() + static_cast<std::ptrdiff_t>(hardSplit));
    imageBytes.insert(imageBytes.end(), 4096, 0xee);
    imageBytes.insert(imageBytes.end(), corruptZip.begin() + static_cast<std::ptrdiff_t>(hardSplit), corruptZip.end());
    imageBytes.insert(imageBytes.end(), 4096, 0);
    const uint64_t goodP1 = imageBytes.size();
    imageBytes.insert(imageBytes.end(), goodZip.begin(), goodZip.begin() + static_cast<std::ptrdiff_t>(goodSplit));
    imageBytes.insert(imageBytes.end(), 4096, 0xdd);
    imageBytes.insert(imageBytes.end(), goodZip.begin() + static_cast<std::ptrdiff_t>(goodSplit), goodZip.end());

    const auto imgPath = tmp.path / "budget-isolation.img";
    writeBytes(imgPath, imageBytes);

    // 1. Per-candidate probe limit stops the corrupt candidate, while the valid candidate STILL recovers!
    {
        CarverOptions opts;
        opts.inputPath = imgPath.string();
        opts.outputDirectory = (tmp.path / "probe-limit-out").string();
        opts.mode = RecoveryMode::Raw;
        opts.reassemblyLimits.maximumSplitProbesPerCandidate = 4;
        FileCarver carver(opts);
        expect(carver.initialize() && !carver.startCarving(),
               "probe limit makes job incomplete rather than silently complete");
        expect(carver.summary().accepted == 1 && carver.summary().skipped == 1 &&
               carver.summary().errors == 0 && carver.summary().stopReason == "reassembly_probe_limit",
               "probe limit isolates hard candidate and lets valid candidate succeed");
        const auto goodOut = fs::path(opts.outputDirectory) / ("recovered_" + std::to_string(goodP1) + ".zip");
        const auto hardOut = fs::path(opts.outputDirectory) / ("recovered_" + std::to_string(hardP1) + ".zip");
        expect(readBytes(goodOut) == goodZip && !fs::exists(hardOut),
               "only valid candidate is published when another hits probe limit");
    }

    // 2. Per-candidate time limit with deterministic injected clock (no sleeping).
    {
        CarverOptions opts;
        opts.inputPath = imgPath.string();
        opts.outputDirectory = (tmp.path / "time-limit-out").string();
        opts.mode = RecoveryMode::Raw;
        opts.limits.timeLimit = std::chrono::milliseconds(0); // global time unlimited
        opts.reassemblyLimits.timeLimitPerCandidate = std::chrono::milliseconds(5);
        int ticks = 0;
        FileCarver carver(opts, [&] {
            return WorkBudget::Clock::time_point{} + std::chrono::milliseconds(ticks++);
        });
        expect(carver.initialize() && !carver.startCarving(),
               "per-candidate time limit reports incomplete job");
        expect(carver.summary().errors == 0 &&
               carver.summary().stopReason == "reassembly_candidate_time_limit",
               "per-candidate time limit records reassembly_candidate_time_limit");
    }

    // 3. Per-candidate reread limit stops a large candidate cleanly.
    {
        CarverOptions opts;
        opts.inputPath = imgPath.string();
        opts.outputDirectory = (tmp.path / "reread-limit-out").string();
        opts.mode = RecoveryMode::Raw;
        opts.reassemblyLimits.maximumRereadBytesPerCandidate = 16 * 1024;
        FileCarver carver(opts);
        expect(carver.initialize() && !carver.startCarving(),
               "reread limit reports incomplete job");
        expect(carver.summary().errors == 0 &&
               carver.summary().stopReason == "reassembly_reread_limit" &&
               carver.summary().accepted == 0,
               "reread limit records reassembly_reread_limit without publishing partial output");
    }
}
} // namespace

int main() {
    anchorIndexTests();
    reassemblyDirectTests();
    budgetIsolationTests();
    if (failures) return EXIT_FAILURE;
    std::cout << "All P2 unit tests passed\n";
    return EXIT_SUCCESS;
}
