#include "zip_classifier.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace {
constexpr size_t ioChunkSize = 64 * 1024;
constexpr size_t maxMetadataXmlBytes = 2 * 1024 * 1024;
constexpr size_t maxRootProbeBytes = 8 * 1024;
constexpr size_t maxMimetypeBytes = 128;

std::string asciiLower(const std::string& input) {
    std::string out = input;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool normalizePackagePath(const std::string& raw, std::string& normalized) {
    normalized.clear();
    if (raw.empty()) return false;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < raw.size() && raw[i] == '/') ++i;
    while (i < raw.size()) {
        size_t next = raw.find('/', i);
        const size_t end = (next == std::string::npos) ? raw.size() : next;
        const std::string seg = raw.substr(i, end - i);
        if (seg.empty() || seg == ".") {
            // Skip redundant slashes and current-directory markers.
        } else if (seg == "..") {
            if (parts.empty()) return false;
            parts.pop_back();
        } else {
            parts.push_back(seg);
        }
        if (next == std::string::npos) break;
        i = next + 1;
    }
    if (parts.empty()) return false;
    for (size_t idx = 0; idx < parts.size(); ++idx) {
        if (idx > 0) normalized.push_back('/');
        normalized += parts[idx];
    }
    return true;
}

bool resolveRelativePath(const std::string& baseFile, const std::string& target, std::string& resolved) {
    if (target.empty()) return false;
    if (target[0] == '/') return normalizePackagePath(target, resolved);
    const size_t slash = baseFile.rfind('/');
    const std::string baseDir = (slash == std::string::npos) ? "" : baseFile.substr(0, slash + 1);
    return normalizePackagePath(baseDir + target, resolved);
}

std::string percentDecodeSafe(const std::string& input) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexVal(input[i + 1]);
            const int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                const uint8_t byte = static_cast<uint8_t>((hi << 4) | lo);
                if (byte != 0) {
                    out.push_back(static_cast<char>(byte));
                    i += 2;
                    continue;
                }
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

bool extractEntryBytes(const CandidateReader& reader, const ZipEntryInfo& entry,
                       size_t maxBytes, bool allowTruncate, std::string& output,
                       bool& truncated) {
    output.clear();
    truncated = false;
    if (reader.budget() && !reader.budget()->check()) return false;
    if (!allowTruncate && entry.unpackedSize > maxBytes) {
        truncated = true;
        return false;
    }

    if (entry.method == 0) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(entry.packedSize, maxBytes));
        if (want < entry.packedSize) truncated = true;
        output.resize(want);
        std::string error;
        if (want > 0 && !reader.readExact(entry.dataOffset, output.data(), want, error)) return false;
        return true;
    }

    if (entry.method != 8) return false;
    z_stream st{};
    if (inflateInit2(&st, -MAX_WBITS) != Z_OK) return false;
    struct Guard {
        z_stream* s;
        ~Guard() { inflateEnd(s); }
    } guard{&st};

    std::array<uint8_t, ioChunkSize> inBuf{};
    std::array<uint8_t, ioChunkSize> outBuf{};
    uint64_t remaining = entry.packedSize;
    uint64_t offset = entry.dataOffset;
    output.reserve(static_cast<size_t>(std::min<uint64_t>(entry.unpackedSize, maxBytes)));
    std::string error;

    for (;;) {
        if (reader.budget() && !reader.budget()->check()) return false;
        if (st.avail_in == 0 && remaining > 0) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(inBuf.size(), remaining));
            if (!reader.readExact(offset, inBuf.data(), chunk, error)) return false;
            offset += chunk;
            remaining -= chunk;
            st.next_in = inBuf.data();
            st.avail_in = static_cast<uInt>(chunk);
        }
        st.next_out = outBuf.data();
        st.avail_out = static_cast<uInt>(outBuf.size());
        const uInt beforeIn = st.avail_in;
        const int rc = inflate(&st, Z_NO_FLUSH);
        const size_t produced = outBuf.size() - st.avail_out;
        if (produced > 0) {
            const size_t space = maxBytes - output.size();
            if (produced > space) {
                output.append(reinterpret_cast<const char*>(outBuf.data()), space);
                truncated = true;
                return allowTruncate;
            }
            output.append(reinterpret_cast<const char*>(outBuf.data()), produced);
            if (allowTruncate && output.size() == maxBytes) {
                truncated = (rc != Z_STREAM_END);
                return true;
            }
        }
        if (rc == Z_STREAM_END) return true;
        if (rc != Z_OK) return false;
        if (produced == 0 && beforeIn == st.avail_in) return false;
    }
}

bool normalizeXmlEncoding(const std::string& raw, std::string& utf8) {
    utf8.clear();
    if (raw.empty()) return false;
    if (raw.size() >= 3 &&
        static_cast<uint8_t>(raw[0]) == 0xef &&
        static_cast<uint8_t>(raw[1]) == 0xbb &&
        static_cast<uint8_t>(raw[2]) == 0xbf) {
        utf8 = raw.substr(3);
    } else if (raw.size() >= 2 &&
               ((static_cast<uint8_t>(raw[0]) == 0xff && static_cast<uint8_t>(raw[1]) == 0xfe) ||
                (static_cast<uint8_t>(raw[0]) == 0xfe && static_cast<uint8_t>(raw[1]) == 0xff))) {
        const bool little = static_cast<uint8_t>(raw[0]) == 0xff;
        if ((raw.size() % 2) != 0) return false;
        utf8.reserve(raw.size() / 2);
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            const uint8_t b0 = static_cast<uint8_t>(raw[i]);
            const uint8_t b1 = static_cast<uint8_t>(raw[i + 1]);
            const uint16_t ch = little ? static_cast<uint16_t>(b0 | (static_cast<uint16_t>(b1) << 8))
                                       : static_cast<uint16_t>((static_cast<uint16_t>(b0) << 8) | b1);
            if (ch == 0) return false;
            if (ch < 0x80) {
                utf8.push_back(static_cast<char>(ch));
            } else if (ch < 0x800) {
                utf8.push_back(static_cast<char>(0xc0 | (ch >> 6)));
                utf8.push_back(static_cast<char>(0x80 | (ch & 0x3f)));
            } else {
                utf8.push_back(static_cast<char>(0xe0 | (ch >> 12)));
                utf8.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3f)));
                utf8.push_back(static_cast<char>(0x80 | (ch & 0x3f)));
            }
        }
    } else {
        utf8 = raw;
    }
    return utf8.find('\0') == std::string::npos;
}

std::string localNameOf(const std::string& qname) {
    const size_t colon = qname.rfind(':');
    return (colon == std::string::npos) ? qname : qname.substr(colon + 1);
}

std::string decodeXmlEntities(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '&') {
            out.push_back(value[i]);
            continue;
        }
        const size_t semi = value.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back(value[i]);
            continue;
        }
        const std::string ent = value.substr(i + 1, semi - i - 1);
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (ent.size() >= 2 && ent[0] == '#') {
            uint32_t code = 0;
            bool ok = true;
            if (ent[1] == 'x' || ent[1] == 'X') {
                if (ent.size() == 2) ok = false;
                for (size_t k = 2; k < ent.size() && ok; ++k) {
                    const char c = ent[k];
                    int d = -1;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
                    else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
                    if (d < 0 || code > 0x10ffffU) ok = false;
                    else code = (code << 4) | static_cast<uint32_t>(d);
                }
            } else {
                for (size_t k = 1; k < ent.size() && ok; ++k) {
                    if (ent[k] < '0' || ent[k] > '9' || code > 0x10ffffU) ok = false;
                    else code = code * 10 + static_cast<uint32_t>(ent[k] - '0');
                }
            }
            if (ok && code > 0 && code < 0x80) out.push_back(static_cast<char>(code));
            else out.append(value, i, semi - i + 1);
        } else {
            out.append(value, i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

bool isXmlSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isXmlNameChar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_' || c == '-' || c == '.' || c == ':' || u >= 0x80;
}

struct XmlElement {
    std::string localName;
    std::vector<std::pair<std::string, std::string>> attributes;

    const std::string* attr(const char* name) const {
        for (const auto& kv : attributes) {
            if (kv.first == name) return &kv.second;
        }
        return nullptr;
    }
};

struct XmlDocument {
    std::string rootLocalName;
    std::vector<XmlElement> elements;
};

bool parseXml(const std::string& rawBytes, bool rootOnly, XmlDocument& doc) {
    doc = {};
    std::string text;
    if (!normalizeXmlEncoding(rawBytes, text)) return false;

    std::vector<std::string> stack;
    bool sawRoot = false;
    size_t i = 0;
    const size_t n = text.size();

    while (i < n) {
        const size_t lt = text.find('<', i);
        if (lt == std::string::npos) {
            if (!rootOnly) {
                // Only whitespace may appear outside the root element.
                for (size_t k = i; k < n; ++k) {
                    if (!isXmlSpace(text[k]) && stack.empty()) return false;
                }
            }
            break;
        }
        if (stack.empty()) {
            for (size_t k = i; k < lt; ++k) {
                if (!isXmlSpace(text[k])) return false;
            }
        }
        i = lt + 1;
        if (i >= n) return false;

        if (text[i] == '?') {
            const size_t end = text.find("?>", i + 1);
            if (end == std::string::npos) return false;
            i = end + 2;
            continue;
        }
        if (text[i] == '!') {
            if (i + 2 < n && text[i + 1] == '-' && text[i + 2] == '-') {
                const size_t end = text.find("-->", i + 3);
                if (end == std::string::npos) return false;
                i = end + 3;
                continue;
            }
            if (i + 8 <= n && text.compare(i + 1, 7, "[CDATA[") == 0) {
                if (stack.empty()) return false;
                const size_t end = text.find("]]>", i + 8);
                if (end == std::string::npos) return false;
                i = end + 3;
                continue;
            }
            // DOCTYPE or entity declaration
            if (i + 8 <= n && text.compare(i + 1, 7, "DOCTYPE") == 0) {
                i += 8;
                int bracketDepth = 0;
                char quote = 0;
                while (i < n) {
                    const char c = text[i++];
                    if (quote != 0) {
                        if (c == quote) quote = 0;
                    } else if (c == '"' || c == '\'') {
                        quote = c;
                    } else if (c == '[') {
                        ++bracketDepth;
                    } else if (c == ']') {
                        if (bracketDepth == 0) return false;
                        --bracketDepth;
                    } else if (c == '>' && bracketDepth == 0) {
                        break;
                    }
                }
                if (quote != 0 || bracketDepth != 0) return false;
                continue;
            }
            return false;
        }
        if (text[i] == '/') {
            if (rootOnly) return false;
            ++i;
            const size_t nameStart = i;
            while (i < n && isXmlNameChar(text[i])) ++i;
            if (i == nameStart) return false;
            const std::string closeName = text.substr(nameStart, i - nameStart);
            while (i < n && isXmlSpace(text[i])) ++i;
            if (i >= n || text[i] != '>') return false;
            ++i;
            if (stack.empty() || stack.back() != closeName) return false;
            stack.pop_back();
            continue;
        }

        // Opening or self-closing tag.
        if (sawRoot && stack.empty()) return false; // multiple top-level roots
        const size_t nameStart = i;
        while (i < n && isXmlNameChar(text[i])) ++i;
        if (i == nameStart) return false;
        const std::string qname = text.substr(nameStart, i - nameStart);
        XmlElement elem;
        elem.localName = localNameOf(qname);
        if (!sawRoot) {
            sawRoot = true;
            doc.rootLocalName = elem.localName;
        }
        if (rootOnly) {
            // Confirm tag syntax minimally up to attribute/whitespace/close.
            if (i < n && (isXmlSpace(text[i]) || text[i] == '>' || text[i] == '/')) return true;
            return false;
        }

        bool selfClosing = false;
        while (i < n) {
            while (i < n && isXmlSpace(text[i])) ++i;
            if (i >= n) return false;
            if (text[i] == '>') {
                ++i;
                break;
            }
            if (text[i] == '/') {
                if (i + 1 >= n || text[i + 1] != '>') return false;
                selfClosing = true;
                i += 2;
                break;
            }
            const size_t attrStart = i;
            while (i < n && isXmlNameChar(text[i])) ++i;
            if (i == attrStart) return false;
            const std::string attrName = localNameOf(text.substr(attrStart, i - attrStart));
            while (i < n && isXmlSpace(text[i])) ++i;
            if (i >= n || text[i] != '=') return false;
            ++i;
            while (i < n && isXmlSpace(text[i])) ++i;
            if (i >= n || (text[i] != '"' && text[i] != '\'')) return false;
            const char quote = text[i++];
            const size_t valStart = i;
            const size_t valEnd = text.find(quote, valStart);
            if (valEnd == std::string::npos) return false;
            elem.attributes.emplace_back(attrName, decodeXmlEntities(text.substr(valStart, valEnd - valStart)));
            i = valEnd + 1;
        }
        if (!selfClosing) {
            if (stack.size() >= 256) return false;
            stack.push_back(qname);
        }
        doc.elements.push_back(std::move(elem));
    }
    return sawRoot && (rootOnly || stack.empty());
}

struct EntryLookup {
    std::unordered_map<std::string, std::vector<size_t>> lowerMap;
    std::unordered_map<std::string, std::vector<size_t>> exactMap;

    explicit EntryLookup(const std::vector<ZipEntryInfo>& entries) {
        for (size_t i = 0; i < entries.size(); ++i) {
            std::string norm;
            if (!normalizePackagePath(entries[i].name, norm)) continue;
            exactMap[norm].push_back(i);
            lowerMap[asciiLower(norm)].push_back(i);
        }
    }

    enum class FindStatus { Missing, Unique, Duplicate };

    FindStatus findLower(const std::string& path, size_t& index) const {
        const std::string key = asciiLower(path);
        auto it = lowerMap.find(key);
        if (it == lowerMap.end()) {
            const std::string decoded = asciiLower(percentDecodeSafe(path));
            if (decoded != key) it = lowerMap.find(decoded);
        }
        if (it == lowerMap.end()) return FindStatus::Missing;
        if (it->second.size() != 1) return FindStatus::Duplicate;
        index = it->second[0];
        return FindStatus::Unique;
    }

    FindStatus findExact(const std::string& path, size_t& index) const {
        auto it = exactMap.find(path);
        if (it == exactMap.end()) {
            const std::string decoded = percentDecodeSafe(path);
            if (decoded != path) it = exactMap.find(decoded);
        }
        if (it == exactMap.end()) return FindStatus::Missing;
        if (it->second.size() != 1) return FindStatus::Duplicate;
        index = it->second[0];
        return FindStatus::Unique;
    }
};

struct SubtypeResult {
    bool matched = false;
    std::string formatId;
    std::string detail;
    std::vector<std::string> warnings;
};

std::string mapOoxmlMainType(const std::string& contentType) {
    const std::string ct = asciiLower(contentType);
    if (ct == "application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml") return "docx";
    if (ct == "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml") return "xlsx";
    if (ct == "application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml") return "pptx";
    return {};
}

bool isKnownOoxmlOtherMainType(const std::string& contentType) {
    const std::string ct = asciiLower(contentType);
    return ct.find("officedocument") != std::string::npos ||
           ct.find("vnd.ms-word.") != std::string::npos ||
           ct.find("vnd.ms-excel.") != std::string::npos ||
           ct.find("vnd.ms-powerpoint.") != std::string::npos;
}

const char* expectedOoxmlRoot(const std::string& formatId) {
    if (formatId == "docx") return "document";
    if (formatId == "xlsx") return "workbook";
    if (formatId == "pptx") return "presentation";
    return "";
}

bool verifyXmlRoot(const CandidateReader& reader, const ZipEntryInfo& entry, const char* expectedRoot) {
    std::string probe;
    bool truncated = false;
    if (!extractEntryBytes(reader, entry, maxRootProbeBytes, true, probe, truncated)) return false;
    XmlDocument doc;
    return parseXml(probe, true, doc) && doc.rootLocalName == expectedRoot;
}

SubtypeResult tryClassifyOoxml(const CandidateReader& reader,
                               const std::vector<ZipEntryInfo>& entries,
                               const EntryLookup& lookup) {
    SubtypeResult res;
    size_t ctIndex = 0;
    size_t relsIndex = 0;
    const auto ctStatus = lookup.findLower("[Content_Types].xml", ctIndex);
    const auto relsStatus = lookup.findLower("_rels/.rels", relsIndex);
    if (ctStatus == EntryLookup::FindStatus::Missing && relsStatus == EntryLookup::FindStatus::Missing) {
        return res;
    }
    if (ctStatus == EntryLookup::FindStatus::Duplicate || relsStatus == EntryLookup::FindStatus::Duplicate) {
        res.warnings.push_back("zip_ooxml_duplicate_package_metadata");
        return res;
    }
    if (ctStatus != EntryLookup::FindStatus::Unique || relsStatus != EntryLookup::FindStatus::Unique) {
        res.warnings.push_back("zip_ooxml_incomplete_package_metadata");
        return res;
    }

    std::string relsBytes, ctBytes;
    bool truncated = false;
    if (!extractEntryBytes(reader, entries[relsIndex], maxMetadataXmlBytes, false, relsBytes, truncated)) {
        res.warnings.push_back(truncated ? "zip_classification_metadata_too_large" : "zip_ooxml_rels_read_failed");
        return res;
    }
    if (!extractEntryBytes(reader, entries[ctIndex], maxMetadataXmlBytes, false, ctBytes, truncated)) {
        res.warnings.push_back(truncated ? "zip_classification_metadata_too_large" : "zip_ooxml_content_types_read_failed");
        return res;
    }

    XmlDocument relsDoc, ctDoc;
    if (!parseXml(relsBytes, false, relsDoc) || relsDoc.rootLocalName != "Relationships") {
        res.warnings.push_back("zip_ooxml_malformed_rels");
        return res;
    }
    if (!parseXml(ctBytes, false, ctDoc) || ctDoc.rootLocalName != "Types") {
        res.warnings.push_back("zip_ooxml_malformed_content_types");
        return res;
    }

    // Locate internal officeDocument relationship target.
    constexpr const char* transitionalRel =
        "http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument";
    constexpr const char* strictRel =
        "http://purl.oclc.org/ooxml/officeDocument/relationships/officeDocument";

    std::set<std::string> mainTargets;
    std::string chosenTarget;
    for (const auto& elem : relsDoc.elements) {
        if (elem.localName != "Relationship") continue;
        const std::string* type = elem.attr("Type");
        const std::string* target = elem.attr("Target");
        if (!type || !target) continue;
        if (*type != transitionalRel && *type != strictRel) continue;
        const std::string* mode = elem.attr("TargetMode");
        if (mode && asciiLower(*mode) == "external") {
            res.warnings.push_back("zip_ooxml_external_main_target");
            return res;
        }
        std::string normTarget;
        if (!normalizePackagePath(*target, normTarget)) {
            res.warnings.push_back("zip_ooxml_invalid_main_target");
            return res;
        }
        mainTargets.insert(asciiLower(normTarget));
        chosenTarget = normTarget;
    }
    if (mainTargets.empty()) {
        res.warnings.push_back("zip_ooxml_missing_office_document_relationship");
        return res;
    }
    if (mainTargets.size() > 1) {
        res.warnings.push_back("zip_ooxml_ambiguous_main_part");
        return res;
    }

    size_t mainEntryIndex = 0;
    const auto mainStatus = lookup.findLower(chosenTarget, mainEntryIndex);
    if (mainStatus == EntryLookup::FindStatus::Duplicate) {
        res.warnings.push_back("zip_ooxml_duplicate_main_part");
        return res;
    }
    if (mainStatus != EntryLookup::FindStatus::Unique) {
        res.warnings.push_back("zip_ooxml_missing_main_part");
        return res;
    }

    // Parse [Content_Types].xml Overrides and Defaults, checking for contradictions.
    std::map<std::string, std::string> overrides;
    std::map<std::string, std::string> defaults;
    std::set<std::string> declaredMainFamilies;
    for (const auto& elem : ctDoc.elements) {
        if (elem.localName == "Override") {
            const std::string* partName = elem.attr("PartName");
            const std::string* contentType = elem.attr("ContentType");
            if (!partName || !contentType) continue;
            std::string normPart;
            if (!normalizePackagePath(*partName, normPart)) continue;
            const std::string key = asciiLower(normPart);
            auto it = overrides.find(key);
            if (it != overrides.end() && asciiLower(it->second) != asciiLower(*contentType)) {
                res.warnings.push_back("zip_ooxml_conflicting_content_types");
                return res;
            }
            overrides[key] = *contentType;
            const std::string family = mapOoxmlMainType(*contentType);
            if (!family.empty()) declaredMainFamilies.insert(family);
        } else if (elem.localName == "Default") {
            const std::string* ext = elem.attr("Extension");
            const std::string* contentType = elem.attr("ContentType");
            if (!ext || !contentType) continue;
            defaults[asciiLower(*ext)] = *contentType;
        }
    }
    if (declaredMainFamilies.size() > 1) {
        res.warnings.push_back("zip_ooxml_conflicting_content_types");
        return res;
    }

    const std::string lowerTarget = asciiLower(chosenTarget);
    std::string targetContentType;
    auto ovIt = overrides.find(lowerTarget);
    if (ovIt == overrides.end()) {
        const std::string decoded = asciiLower(percentDecodeSafe(chosenTarget));
        if (decoded != lowerTarget) ovIt = overrides.find(decoded);
    }
    if (ovIt != overrides.end()) {
        targetContentType = ovIt->second;
    } else {
        const size_t dot = lowerTarget.rfind('.');
        if (dot != std::string::npos && dot + 1 < lowerTarget.size()) {
            const auto defIt = defaults.find(lowerTarget.substr(dot + 1));
            if (defIt != defaults.end()) targetContentType = defIt->second;
        }
    }
    if (targetContentType.empty()) {
        res.warnings.push_back("zip_ooxml_missing_main_content_type");
        return res;
    }

    const std::string format = mapOoxmlMainType(targetContentType);
    if (format.empty()) {
        if (isKnownOoxmlOtherMainType(targetContentType)) {
            res.warnings.push_back("zip_ooxml_unsupported_subtype");
        } else {
            res.warnings.push_back("zip_ooxml_unrecognized_main_content_type");
        }
        return res;
    }
    if (!declaredMainFamilies.empty() && *declaredMainFamilies.begin() != format) {
        res.warnings.push_back("zip_ooxml_conflicting_content_types");
        return res;
    }

    if (!verifyXmlRoot(reader, entries[mainEntryIndex], expectedOoxmlRoot(format))) {
        res.warnings.push_back("zip_ooxml_invalid_main_part_xml");
        return res;
    }

    res.matched = true;
    res.formatId = format;
    res.detail = "OOXML main part " + chosenTarget + " verified via _rels/.rels and [Content_Types].xml";
    return res;
}

SubtypeResult tryClassifyHwpx(const CandidateReader& reader,
                              const std::vector<ZipEntryInfo>& entries,
                              const EntryLookup& lookup) {
    SubtypeResult res;
    size_t mimeIdx = 0;
    const auto mimeStatus = lookup.findExact("mimetype", mimeIdx);
    if (mimeStatus == EntryLookup::FindStatus::Missing) return res;
    if (mimeStatus == EntryLookup::FindStatus::Duplicate) {
        res.warnings.push_back("zip_hwpx_duplicate_mimetype");
        return res;
    }

    std::string mimeBytes;
    bool truncated = false;
    if (!extractEntryBytes(reader, entries[mimeIdx], maxMimetypeBytes, false, mimeBytes, truncated)) {
        return res;
    }
    if (mimeBytes != "application/hwp+zip") {
        // Other OCF packages (e.g., EPUB, ODT) are plain ZIP to P3; not a warning.
        return res;
    }

    size_t containerIdx = 0;
    size_t versionIdx = 0;
    const auto containerStatus = lookup.findExact("META-INF/container.xml", containerIdx);
    const auto versionStatus = lookup.findExact("version.xml", versionIdx);
    if (containerStatus == EntryLookup::FindStatus::Duplicate ||
        versionStatus == EntryLookup::FindStatus::Duplicate) {
        res.warnings.push_back("zip_hwpx_duplicate_package_metadata");
        return res;
    }
    if (containerStatus != EntryLookup::FindStatus::Unique ||
        versionStatus != EntryLookup::FindStatus::Unique) {
        res.warnings.push_back("zip_hwpx_incomplete_package_metadata");
        return res;
    }

    std::string containerBytes, versionBytes;
    if (!extractEntryBytes(reader, entries[containerIdx], maxMetadataXmlBytes, false, containerBytes, truncated)) {
        res.warnings.push_back(truncated ? "zip_classification_metadata_too_large" : "zip_hwpx_container_read_failed");
        return res;
    }
    if (!extractEntryBytes(reader, entries[versionIdx], maxMetadataXmlBytes, false, versionBytes, truncated)) {
        res.warnings.push_back(truncated ? "zip_classification_metadata_too_large" : "zip_hwpx_version_read_failed");
        return res;
    }

    XmlDocument containerDoc, versionDoc;
    if (!parseXml(containerBytes, false, containerDoc) || containerDoc.rootLocalName != "container") {
        res.warnings.push_back("zip_hwpx_malformed_container");
        return res;
    }
    if (!parseXml(versionBytes, false, versionDoc) || versionDoc.rootLocalName != "HCFVersion") {
        res.warnings.push_back("zip_hwpx_malformed_version");
        return res;
    }

    std::set<std::string> hpfPaths;
    for (const auto& elem : containerDoc.elements) {
        if (elem.localName != "rootfile") continue;
        const std::string* fullPath = elem.attr("full-path");
        const std::string* mediaType = elem.attr("media-type");
        if (!fullPath || !mediaType) continue;
        if (*mediaType == "application/hwpml-package+xml") {
            std::string norm;
            if (!normalizePackagePath(*fullPath, norm)) {
                res.warnings.push_back("zip_hwpx_invalid_rootfile_path");
                return res;
            }
            hpfPaths.insert(norm);
        } else {
            res.warnings.push_back("zip_hwpx_conflicting_rootfile_media_type");
            return res;
        }
    }
    if (hpfPaths.empty()) {
        res.warnings.push_back("zip_hwpx_missing_package_rootfile");
        return res;
    }
    if (hpfPaths.size() > 1) {
        res.warnings.push_back("zip_hwpx_ambiguous_rootfile");
        return res;
    }

    const std::string hpfPath = *hpfPaths.begin();
    size_t hpfIdx = 0;
    const auto hpfStatus = lookup.findExact(hpfPath, hpfIdx);
    if (hpfStatus == EntryLookup::FindStatus::Duplicate) {
        res.warnings.push_back("zip_hwpx_duplicate_hpf");
        return res;
    }
    if (hpfStatus != EntryLookup::FindStatus::Unique) {
        res.warnings.push_back("zip_hwpx_missing_hpf");
        return res;
    }

    std::string hpfBytes;
    if (!extractEntryBytes(reader, entries[hpfIdx], maxMetadataXmlBytes, false, hpfBytes, truncated)) {
        res.warnings.push_back(truncated ? "zip_classification_metadata_too_large" : "zip_hwpx_hpf_read_failed");
        return res;
    }
    XmlDocument hpfDoc;
    if (!parseXml(hpfBytes, false, hpfDoc) || hpfDoc.rootLocalName != "package") {
        res.warnings.push_back("zip_hwpx_malformed_hpf");
        return res;
    }

    std::map<std::string, std::string> manifestIdToPath;
    std::vector<std::string> spineIds;
    std::string headerPath;
    auto resolveHpfItem = [&](const std::string& href, std::string& out) -> bool {
        // Real Hancom HWPX files often use package-root-relative hrefs (e.g. "Contents/section0.xml"),
        // whereas OPF-relative writers use paths relative to content.hpf (e.g. "section0.xml").
        std::string rootRel;
        size_t dummy = 0;
        if (normalizePackagePath(href, rootRel) &&
            lookup.findExact(rootRel, dummy) != EntryLookup::FindStatus::Missing) {
            out = std::move(rootRel);
            return true;
        }
        std::string dirRel;
        if (resolveRelativePath(hpfPath, href, dirRel)) {
            out = std::move(dirRel);
            return true;
        }
        return false;
    };
    for (const auto& elem : hpfDoc.elements) {
        if (elem.localName == "item") {
            const std::string* id = elem.attr("id");
            const std::string* href = elem.attr("href");
            if (!id || !href || id->empty() || href->empty()) continue;
            std::string resolved;
            if (!resolveHpfItem(*href, resolved)) continue;
            manifestIdToPath[*id] = resolved;
            if (*id == "header" ||
                (resolved.size() >= 10 && resolved.compare(resolved.size() - 10, 10, "header.xml") == 0)) {
                headerPath = resolved;
            }
        } else if (elem.localName == "itemref") {
            const std::string* idref = elem.attr("idref");
            if (idref && !idref->empty()) spineIds.push_back(*idref);
        }
    }

    if (headerPath.empty() || spineIds.empty()) {
        res.warnings.push_back("zip_hwpx_incomplete_hpf_manifest_or_spine");
        return res;
    }

    size_t headerIdx = 0;
    if (lookup.findExact(headerPath, headerIdx) != EntryLookup::FindStatus::Unique ||
        !verifyXmlRoot(reader, entries[headerIdx], "head")) {
        res.warnings.push_back("zip_hwpx_missing_or_invalid_header");
        return res;
    }

    size_t verifiedSections = 0;
    for (const auto& idref : spineIds) {
        auto it = manifestIdToPath.find(idref);
        if (it == manifestIdToPath.end()) {
            res.warnings.push_back("zip_hwpx_missing_spine_item");
            return res;
        }
        size_t partIdx = 0;
        if (lookup.findExact(it->second, partIdx) != EntryLookup::FindStatus::Unique) {
            res.warnings.push_back("zip_hwpx_missing_spine_part");
            return res;
        }
        // Real Hancom HWPX spines commonly list header.xml before section0.xml.
        if (it->second == headerPath) continue;
        if (verifiedSections == 0) {
            if (!verifyXmlRoot(reader, entries[partIdx], "sec")) {
                res.warnings.push_back("zip_hwpx_invalid_section_xml");
                return res;
            }
        }
        ++verifiedSections;
    }
    if (verifiedSections == 0) {
        res.warnings.push_back("zip_hwpx_missing_section");
        return res;
    }

    res.matched = true;
    res.formatId = "hwpx";
    res.detail = "HWPX package " + hpfPath + " verified (mimetype, version.xml, header, " +
                 std::to_string(verifiedSections) + " spine section(s))";
    return res;
}
} // namespace

ZipClassification classifyZipPackage(const CandidateReader& reader,
                                     const std::vector<ZipEntryInfo>& entries) {
    ZipClassification result;
    if (entries.empty()) return result;

    // Fast path: skip building index if none of the package marker names exist.
    bool hasOoxmlMarker = false;
    bool hasHwpxMarker = false;
    for (const auto& entry : entries) {
        std::string norm;
        if (!normalizePackagePath(entry.name, norm)) continue;
        const std::string lower = asciiLower(norm);
        if (lower == "[content_types].xml" || lower == "_rels/.rels") hasOoxmlMarker = true;
        if (norm == "mimetype") hasHwpxMarker = true;
    }
    if (!hasOoxmlMarker && !hasHwpxMarker) return result;

    const EntryLookup lookup(entries);
    const SubtypeResult ooxml = hasOoxmlMarker ? tryClassifyOoxml(reader, entries, lookup) : SubtypeResult{};
    const SubtypeResult hwpx = hasHwpxMarker ? tryClassifyHwpx(reader, entries, lookup) : SubtypeResult{};

    if (ooxml.matched && hwpx.matched) {
        result.warnings.push_back("zip_classification_ambiguous");
        return result;
    }
    if (ooxml.matched) {
        // Also guard against a ZIP that carries both OOXML and HWPX mimetype.
        if (hasHwpxMarker) {
            size_t mimeIdx = 0;
            std::string mimeBytes;
            bool truncated = false;
            if (lookup.findExact("mimetype", mimeIdx) == EntryLookup::FindStatus::Unique &&
                extractEntryBytes(reader, entries[mimeIdx], maxMimetypeBytes, false, mimeBytes, truncated) &&
                mimeBytes == "application/hwp+zip") {
                result.warnings.push_back("zip_classification_ambiguous");
                return result;
            }
        }
        result.formatId = ooxml.formatId;
        result.detail = ooxml.detail;
        result.warnings = ooxml.warnings;
        return result;
    }
    if (hwpx.matched) {
        result.formatId = hwpx.formatId;
        result.detail = hwpx.detail;
        result.warnings = hwpx.warnings;
        return result;
    }

    result.warnings.insert(result.warnings.end(), ooxml.warnings.begin(), ooxml.warnings.end());
    result.warnings.insert(result.warnings.end(), hwpx.warnings.begin(), hwpx.warnings.end());
    return result;
}
