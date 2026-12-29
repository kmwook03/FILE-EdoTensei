#include "carver.hpp"

#include <zlib.h>

#include <csignal>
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
        char pattern[] = "/tmp/fileedo-p5-unit-XXXXXX";
        const char* directory = mkdtemp(pattern);
        if (!directory) throw std::runtime_error("cannot create temporary directory");
        path = directory;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

void writeBytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("cannot write fixture");
}

void put(std::vector<uint8_t>& bytes, size_t at, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
}

std::vector<uint8_t> makeStoreZip(const std::string& name, const std::vector<uint8_t>& payload) {
    const uint32_t crc = static_cast<uint32_t>(crc32(0, payload.data(), static_cast<uInt>(payload.size())));
    std::vector<uint8_t> bytes(30, 0);
    put(bytes, 0, 0x04034b50, 4);
    put(bytes, 4, 10, 2);
    put(bytes, 14, crc, 4);
    put(bytes, 18, payload.size(), 4);
    put(bytes, 22, payload.size(), 4);
    put(bytes, 26, name.size(), 2);
    bytes.insert(bytes.end(), name.begin(), name.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    const size_t cdOff = bytes.size();
    bytes.resize(cdOff + 46, 0);
    put(bytes, cdOff, 0x02014b50, 4);
    put(bytes, cdOff + 4, 10, 2);
    put(bytes, cdOff + 6, 10, 2);
    put(bytes, cdOff + 16, crc, 4);
    put(bytes, cdOff + 20, payload.size(), 4);
    put(bytes, cdOff + 24, payload.size(), 4);
    put(bytes, cdOff + 28, name.size(), 2);
    bytes.insert(bytes.end(), name.begin(), name.end());
    const size_t cdSize = bytes.size() - cdOff;
    const size_t eocd = bytes.size();
    bytes.resize(eocd + 22, 0);
    put(bytes, eocd, 0x06054b50, 4);
    put(bytes, eocd + 8, 1, 2);
    put(bytes, eocd + 10, 1, 2);
    put(bytes, eocd + 12, cdSize, 4);
    put(bytes, eocd + 16, cdOff, 4);
    return bytes;
}

void signalFlagTest() {
    volatile std::sig_atomic_t flag = 0;
    WorkBudget budget;
    budget.setSignalFlag(&flag);
    expect(budget.check() && budget.stopReason() == StopReason::None, "unset signal flag allows work");
    flag = 1;
    expect(!budget.check() && budget.stopReason() == StopReason::Cancelled,
           "raised signal flag latches StopReason::Cancelled");
}

void pathConflictTests() {
    TemporaryDirectory tmp;
    const auto img = tmp.path / "disk.img";
    writeBytes(img, std::vector<uint8_t>(4096, 0));
    const auto regularOut = tmp.path / "not-a-dir";
    writeBytes(regularOut, {'x'});
    const auto dirPath = tmp.path / "subdir";
    fs::create_directory(dirPath);

    {
        CarverOptions opts;
        opts.inputPath = dirPath.string();
        FileCarver carver(opts);
        expect(!carver.initialize(), "directory input is rejected");
    }
    {
        CarverOptions opts;
        opts.inputPath = img.string();
        opts.outputDirectory = img.string();
        FileCarver carver(opts);
        expect(!carver.initialize(), "output equal to input is rejected");
    }
    {
        CarverOptions opts;
        opts.inputPath = img.string();
        opts.outputDirectory = regularOut.string();
        FileCarver carver(opts);
        expect(!carver.initialize(), "existing regular file as output directory is rejected");
    }
    {
        CarverOptions opts;
        opts.inputPath = img.string();
        opts.outputDirectory = (tmp.path / "ok-out").string();
        opts.reportPath = dirPath.string();
        FileCarver carver(opts);
        expect(!carver.initialize(), "directory as report path is rejected");
    }
}

void phaseBudgetAndContiguousFirstTest() {
    TemporaryDirectory tmp;
    const std::vector<uint8_t> jpeg = {0xff, 0xd8, 0xff, 0xe0, 0x00, 0x02, 0xff, 0xd9};
    const auto fragZip = makeStoreZip("split.bin", std::vector<uint8_t>(32768, 'Z'));
    const size_t split = 16384;

    std::vector<uint8_t> image(4096, 0);
    image.insert(image.end(), jpeg.begin(), jpeg.end());
    image.insert(image.end(), 4096, 0);
    image.insert(image.end(), fragZip.begin(), fragZip.begin() + static_cast<std::ptrdiff_t>(split));
    image.insert(image.end(), 4096, 0xaa);
    image.insert(image.end(), fragZip.begin() + static_cast<std::ptrdiff_t>(split), fragZip.end());

    const auto imgPath = tmp.path / "phase-budget.img";
    writeBytes(imgPath, image);

    // Give reassembly phase a tiny 1ms budget that expires immediately on our synthetic clock,
    // while global time limit is unlimited: the contiguous JPEG must STILL be published!
    CarverOptions opts;
    opts.inputPath = imgPath.string();
    opts.outputDirectory = (tmp.path / "out").string();
    opts.mode = RecoveryMode::Raw;
    opts.limits.timeLimit = std::chrono::milliseconds(0);
    opts.reassemblyLimits.totalTimeLimit = std::chrono::milliseconds(1);

    int ticks = 0;
    FileCarver carver(opts, [&] {
        return WorkBudget::Clock::time_point{} + std::chrono::milliseconds(ticks++);
    });
    expect(carver.initialize() && !carver.startCarving(),
           "expired reassembly phase budget marks job incomplete");
    expect(carver.summary().accepted == 1 && carver.summary().outputBytes == jpeg.size() &&
           carver.summary().errors == 0 && carver.summary().stopReason == "reassembly_time_limit",
           "contiguous JPEG survives even when reassembly phase hits reassembly_time_limit");
    expect(fs::exists(fs::path(opts.outputDirectory) / "recovered_4096.jpg"),
           "contiguous JPEG file is already on disk");
}
} // namespace

int main() {
    signalFlagTest();
    pathConflictTests();
    phaseBudgetAndContiguousFirstTest();
    if (failures) return EXIT_FAILURE;
    std::cout << "All P5 unit tests passed\n";
    return EXIT_SUCCESS;
}
