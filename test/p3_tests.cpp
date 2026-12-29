#include "format_carver.hpp"
#include "zip_classifier.hpp"

#include <zlib.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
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
        char pattern[] = "/tmp/fileedo-p3-unit-XXXXXX";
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

std::vector<uint8_t> deflateRaw(const std::string& input) {
    z_stream st{};
    if (deflateInit2(&st, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }
    std::vector<uint8_t> output(deflateBound(&st, static_cast<uLong>(input.size())) + 64);
    st.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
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

struct ZipSpecEntry {
    std::string name;
    std::string content;
    uint16_t method = 8;
};

std::vector<uint8_t> buildZip(const std::vector<ZipSpecEntry>& entries) {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> cd;
    for (const auto& e : entries) {
        const uint32_t crc = static_cast<uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(e.content.data()), static_cast<uInt>(e.content.size())));
        std::vector<uint8_t> packed;
        if (e.method == 8) packed = deflateRaw(e.content);
        else packed.assign(e.content.begin(), e.content.end());
        const uint16_t ver = (e.method == 8) ? 20 : 10;
        const size_t localOff = bytes.size();
        bytes.resize(localOff + 30, 0);
        put(bytes, localOff, 0x04034b50, 4);
        put(bytes, localOff + 4, ver, 2);
        put(bytes, localOff + 8, e.method, 2);
        put(bytes, localOff + 14, crc, 4);
        put(bytes, localOff + 18, packed.size(), 4);
        put(bytes, localOff + 22, e.content.size(), 4);
        put(bytes, localOff + 26, e.name.size(), 2);
        bytes.insert(bytes.end(), e.name.begin(), e.name.end());
        bytes.insert(bytes.end(), packed.begin(), packed.end());

        const size_t cdOff = cd.size();
        cd.resize(cdOff + 46, 0);
        put(cd, cdOff, 0x02014b50, 4);
        put(cd, cdOff + 4, ver, 2);
        put(cd, cdOff + 6, ver, 2);
        put(cd, cdOff + 10, e.method, 2);
        put(cd, cdOff + 16, crc, 4);
        put(cd, cdOff + 20, packed.size(), 4);
        put(cd, cdOff + 24, e.content.size(), 4);
        put(cd, cdOff + 28, e.name.size(), 2);
        put(cd, cdOff + 42, localOff, 4);
        cd.insert(cd.end(), e.name.begin(), e.name.end());
    }
    const size_t cdStart = bytes.size();
    bytes.insert(bytes.end(), cd.begin(), cd.end());
    const size_t eocd = bytes.size();
    bytes.resize(eocd + 22, 0);
    put(bytes, eocd, 0x06054b50, 4);
    put(bytes, eocd + 8, entries.size(), 2);
    put(bytes, eocd + 10, entries.size(), 2);
    put(bytes, eocd + 12, cd.size(), 4);
    put(bytes, eocd + 16, cdStart, 4);
    return bytes;
}

std::string toUtf16Le(const std::string& ascii) {
    std::string out;
    out.push_back(static_cast<char>(0xff));
    out.push_back(static_cast<char>(0xfe));
    for (char c : ascii) {
        out.push_back(c);
        out.push_back('\0');
    }
    return out;
}

std::vector<ZipSpecEntry> makeDocxEntries(bool strictUri = false, const std::string& mainPath = "word/document.xml") {
    const std::string relUri = strictUri
        ? "http://purl.oclc.org/ooxml/officeDocument/relationships/officeDocument"
        : "http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument";
    return {
        {"[Content_Types].xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
         "<!-- <Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/> -->"
         "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
         "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
         "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
         "<Override PartName=\"/" + mainPath + "\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
         "</Types>"},
        {"_rels/.rels",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
         "<Relationship Id=\"rId1\" Type=\"" + relUri + "\" Target=\"" + mainPath + "\"/>"
         "</Relationships>"},
        {mainPath,
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
         "<w:body><w:p><w:r><w:t>Hello DOCX</w:t></w:r></w:p></w:body></w:document>"}
    };
}

std::vector<ZipSpecEntry> makeXlsxEntries() {
    return {
        {"[content_types].xml",
         "\xef\xbb\xbf<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
         "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
         "</Types>"},
        {"_rels/.rels",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
         "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"/xl/workbook.xml\"/>"
         "</Relationships>"},
        {"xl/workbook.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"><sheets/></workbook>"}
    };
}

std::vector<ZipSpecEntry> makePptxEntries() {
    return {
        {"[Content_Types].xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
         "<Override PartName=\"/ppt/presentation.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml\"/>"
         "</Types>"},
        {"_rels/.rels",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
         "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"ppt/presentation.xml\"/>"
         "</Relationships>"},
        {"ppt/presentation.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<p:presentation xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\"/>"}
    };
}

std::vector<ZipSpecEntry> makeHwpxEntries(bool hancomStyleHrefs = true, bool headerInSpine = true) {
    const std::string headerHref = hancomStyleHrefs ? "Contents/header.xml" : "header.xml";
    const std::string sectionHref = hancomStyleHrefs ? "Contents/section0.xml" : "section0.xml";
    const std::string spine = headerInSpine
        ? "<opf:itemref idref=\"header\" linear=\"yes\"/><opf:itemref idref=\"section0\" linear=\"yes\"/>"
        : "<opf:itemref idref=\"section0\" linear=\"yes\"/>";
    return {
        {"mimetype", "application/hwp+zip", 0},
        {"version.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<hv:HCFVersion xmlns:hv=\"http://www.hancom.co.kr/hwpml/2011/version\" tagetApplication=\"WORDPROCESSOR\"/>"},
        {"META-INF/container.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<ocf:container xmlns:ocf=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
         "<ocf:rootfiles><ocf:rootfile full-path=\"Contents/content.hpf\" media-type=\"application/hwpml-package+xml\"/></ocf:rootfiles>"
         "</ocf:container>"},
        {"Contents/content.hpf",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<opf:package xmlns:opf=\"http://www.idpf.org/2007/opf/\">"
         "<opf:manifest>"
         "<opf:item id=\"header\" href=\"" + headerHref + "\" media-type=\"application/xml\"/>"
         "<opf:item id=\"section0\" href=\"" + sectionHref + "\" media-type=\"application/xml\"/>"
         "</opf:manifest>"
         "<opf:spine>" + spine + "</opf:spine>"
         "</opf:package>"},
        {"Contents/header.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<hh:head xmlns:hh=\"http://www.hancom.co.kr/hwpml/2011/head\" version=\"1.4\"/>"},
        {"Contents/section0.xml",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<hs:sec xmlns:hs=\"http://www.hancom.co.kr/hwpml/2011/section\"><hp:p/></hs:sec>"}
    };
}

bool hasWarning(const ValidationResult& vr, const std::string& needle) {
    for (const auto& d : vr.diagnostics) {
        if (d.find(needle) != std::string::npos) return true;
    }
    return false;
}
} // namespace

int main() {
    TemporaryDirectory tmp;
    const auto dummy = tmp.path / "dummy.img";
    {
        std::ofstream out(dummy, std::ios::binary);
        out.put('\0');
    }
    ImageReader image;
    std::string error;
    expect(image.open(dummy.string(), error), "dummy image opens");

    FormatRegistry registry;
    const FormatCarver* zipCarver = registry.byId("zip");
    expect(zipCarver != nullptr, "zip carver registered");

    auto validateZip = [&](const std::vector<uint8_t>& archive, WorkBudget* budget = nullptr) {
        RecoveryCandidate cand;
        cand.formatId = "zip";
        cand.residentData = archive;
        return zipCarver->validate(image, cand, budget);
    };

    // 1. Positive classification for all five formats + variations.
    {
        const auto plain = buildZip({{"hello.txt", "plain zip"}});
        const auto vr = validateZip(plain);
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty(), "plain ZIP stays zip");
    }
    {
        const auto docx = buildZip(makeDocxEntries(false, "word/document.xml"));
        const auto vr = validateZip(docx);
        expect(vr.state == ValidationState::Valid && vr.detectedFormat == "docx",
               "standard DOCX classified as docx (comments ignored)");

        RecoveryCandidate cand;
        cand.formatId = "zip";
        cand.startOffset = 4096;
        cand.residentData = docx;
        RecoveryResult result;
        expect(zipCarver->recover(image, cand, vr, (tmp.path / "out-docx").string(), result, error),
               "DOCX recovers cleanly");
        expect(result.candidate.formatId == "docx" &&
               fs::path(result.outputPath).extension() == ".docx",
               "DOCX output path and report format use docx");
        std::ifstream in(result.outputPath, std::ios::binary);
        const std::vector<uint8_t> disk{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        expect(disk == docx, "DOCX recovery preserves exact archive bytes");
    }
    {
        const auto strictDocx = buildZip(makeDocxEntries(true, "word/custom_main.xml"));
        const auto vr = validateZip(strictDocx);
        expect(vr.state == ValidationState::Valid && vr.detectedFormat == "docx",
               "strict OOXML with custom main path classified as docx");
    }
    {
        auto utf16DocxEntries = makeDocxEntries();
        utf16DocxEntries[1].content = toUtf16Le(utf16DocxEntries[1].content);
        const auto vr = validateZip(buildZip(utf16DocxEntries));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat == "docx",
               "UTF-16 LE BOM _rels/.rels handled cleanly");
    }
    {
        const auto vr = validateZip(buildZip(makeXlsxEntries()));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat == "xlsx",
               "XLSX with case-insensitive [content_types].xml and UTF-8 BOM classified as xlsx");
    }
    {
        const auto vr = validateZip(buildZip(makePptxEntries()));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat == "pptx",
               "PPTX classified as pptx");
    }
    {
        const auto vr1 = validateZip(buildZip(makeHwpxEntries(true, true)));
        expect(vr1.state == ValidationState::Valid && vr1.detectedFormat == "hwpx",
               "Hancom-style HWPX (package-root hrefs, header in spine) classified as hwpx");
        const auto vr2 = validateZip(buildZip(makeHwpxEntries(false, false)));
        expect(vr2.state == ValidationState::Valid && vr2.detectedFormat == "hwpx",
               "OPF-relative HWPX classified as hwpx");
    }

    // 2. Spoofing, contradictions, ambiguity, and unsupported subtypes stay plain ZIP.
    {
        const auto fakeDocx = buildZip({{"word/document.xml", "<w:document/>"}});
        const auto vr = validateZip(fakeDocx);
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty(),
               "ZIP with only word/document.xml is not misclassified as docx");
    }
    {
        auto missingMain = makeDocxEntries();
        missingMain.pop_back();
        const auto vr = validateZip(buildZip(missingMain));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_missing_main_part"),
               "OOXML with missing main part falls back to zip");
    }
    {
        auto conflicting = makeDocxEntries();
        conflicting[0].content =
            "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
            "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
            "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
            "</Types>";
        const auto vr = validateZip(buildZip(conflicting));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_conflicting_content_types"),
               "conflicting OOXML main types fall back to zip");
    }
    {
        auto docm = makeDocxEntries();
        docm[0].content =
            "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
            "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.ms-word.document.macroEnabled.main+xml\"/>"
            "</Types>";
        const auto vr = validateZip(buildZip(docm));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_unsupported_subtype"),
               "macro-enabled docm is not mislabeled as docx");
    }
    {
        auto external = makeDocxEntries();
        external[1].content =
            "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
            "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" "
            "Target=\"word/document.xml\" TargetMode=\"External\"/>"
            "</Relationships>";
        const auto vr = validateZip(buildZip(external));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_external_main_target"),
               "external OOXML main target rejected from classification");
    }
    {
        auto wrongRoot = makeDocxEntries();
        wrongRoot[2].content = "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"/>";
        const auto vr = validateZip(buildZip(wrongRoot));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_invalid_main_part_xml"),
               "DOCX with workbook root XML falls back to zip");
    }
    {
        auto dupCt = makeDocxEntries();
        dupCt.push_back({"[content_types].xml", dupCt[0].content});
        const auto vr = validateZip(buildZip(dupCt));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_ooxml_duplicate_package_metadata"),
               "duplicate [Content_Types].xml falls back to zip");
    }
    {
        const auto epub = buildZip({
            {"mimetype", "application/epub+zip", 0},
            {"META-INF/container.xml",
             "<container><rootfiles><rootfile full-path=\"content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>"}
        });
        const auto vr = validateZip(epub);
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() && vr.diagnostics.empty(),
               "EPUB stays plain zip without false HWPX warnings");
    }
    {
        auto noVersion = makeHwpxEntries();
        noVersion.erase(noVersion.begin() + 1);
        const auto vr = validateZip(buildZip(noVersion));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_hwpx_incomplete_package_metadata"),
               "HWPX missing version.xml falls back to zip");
    }
    {
        auto badSec = makeHwpxEntries();
        badSec.back().content = "<wrongroot/>";
        const auto vr = validateZip(buildZip(badSec));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_hwpx_invalid_section_xml"),
               "HWPX with invalid section root falls back to zip");
    }
    {
        // Polyglot containing both valid DOCX and valid HWPX structures -> ambiguous -> stays zip.
        auto poly = makeDocxEntries();
        const auto hwpx = makeHwpxEntries();
        poly.insert(poly.end(), hwpx.begin(), hwpx.end());
        const auto vr = validateZip(buildZip(poly));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_classification_ambiguous"),
               "polyglot DOCX+HWPX package stays zip with ambiguity warning");
    }
    {
        // Oversized metadata XML (> 2 MiB) is bounded and falls back to zip safely.
        auto huge = makeDocxEntries();
        huge[0].content = "<Types>" + std::string(2 * 1024 * 1024 + 64, ' ') + "</Types>";
        const auto vr = validateZip(buildZip(huge));
        expect(vr.state == ValidationState::Valid && vr.detectedFormat.empty() &&
               hasWarning(vr, "zip_classification_metadata_too_large"),
               "oversized classification metadata stays bounded and falls back to zip");
    }

    if (failures) return EXIT_FAILURE;
    std::cout << "All P3 unit tests passed\n";
    return EXIT_SUCCESS;
}
