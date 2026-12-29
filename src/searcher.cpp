#include "searcher.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <queue>
#include <utility>

void Searcher::build(const std::vector<FormatDescriptor>& formats) {
    struct BuildNode {
        std::array<int, 256> next;
        size_t fail = 0;
        std::vector<PatternMetadata> outputs;
        BuildNode() { next.fill(-1); }
    };

    std::vector<BuildNode> nodes(1);
    for (size_t fi = 0; fi < formats.size(); ++fi) {
        for (const auto& pattern : formats[fi].patterns) {
            if (pattern.bytes.empty()) continue;
            size_t node = 0;
            for (uint8_t byte : pattern.bytes) {
                if (nodes[node].next[byte] < 0) {
                    nodes[node].next[byte] = static_cast<int>(nodes.size());
                    nodes.emplace_back();
                }
                node = static_cast<size_t>(nodes[node].next[byte]);
            }
            nodes[node].outputs.push_back(
                {fi, pattern.id, pattern.kind, pattern.bytes.size()});
        }
    }

    std::queue<size_t> queue;
    for (size_t b = 0; b < 256; ++b) {
        int child = nodes[0].next[b];
        if (child < 0) nodes[0].next[b] = 0;
        else queue.push(static_cast<size_t>(child));
    }
    while (!queue.empty()) {
        const size_t current = queue.front();
        queue.pop();
        for (size_t b = 0; b < 256; ++b) {
            int child = nodes[current].next[b];
            if (child < 0) {
                nodes[current].next[b] = nodes[nodes[current].fail].next[b];
                continue;
            }
            const size_t ci = static_cast<size_t>(child);
            const size_t fallback = static_cast<size_t>(nodes[nodes[current].fail].next[b]);
            nodes[ci].fail = fallback;
            nodes[ci].outputs.insert(nodes[ci].outputs.end(),
                                     nodes[fallback].outputs.begin(),
                                     nodes[fallback].outputs.end());
            queue.push(ci);
        }
    }

    const size_t numStates = nodes.size();
    outputs_.clear();
    outputs_.resize(numStates);
    for (size_t s = 0; s < numStates; ++s) {
        outputs_[s] = std::move(nodes[s].outputs);
    }

    transitions16_.clear();
    transitions32_.clear();
    use16_ = numStates <= 0x7fffU;
    if (use16_) {
        transitions16_.resize(numStates * 256);
        for (size_t s = 0; s < numStates; ++s) {
            uint16_t* row = transitions16_.data() + (s << 8);
            for (size_t b = 0; b < 256; ++b) {
                const uint16_t next = static_cast<uint16_t>(nodes[s].next[b]);
                row[b] = outputs_[next].empty() ? next : static_cast<uint16_t>(next | 0x8000U);
            }
        }
    } else {
        transitions32_.resize(numStates * 256);
        for (size_t s = 0; s < numStates; ++s) {
            uint32_t* row = transitions32_.data() + (s << 8);
            for (size_t b = 0; b < 256; ++b) {
                const uint32_t next = static_cast<uint32_t>(nodes[s].next[b]);
                row[b] = outputs_[next].empty() ? next : (next | 0x80000000U);
            }
        }
    }
    reset();
}

void Searcher::reset() {
    state_ = 0;
    nextOffset_ = 0;
    streaming_ = false;
}

std::vector<SearchMatch> Searcher::feed(const uint8_t* data, size_t size,
                                        uint64_t absoluteOffset, WorkBudget* budget, size_t* bytesProcessed) {
    std::vector<SearchMatch> matches;
    if (bytesProcessed) *bytesProcessed = 0;
    if (outputs_.empty() || data == nullptr || size == 0) return matches;
    if (size > std::numeric_limits<uint64_t>::max() - absoluteOffset) return matches;
    if (!streaming_ || absoluteOffset != nextOffset_) state_ = 0;
    streaming_ = true;

    size_t processed = 0;
    bool stopped = false;
    size_t state = state_;
    constexpr size_t checkStride = 4096;

    auto emitOutputs = [&](size_t s, size_t index) {
        const uint64_t end = absoluteOffset + static_cast<uint64_t>(index) + 1;
        for (const auto& metadata : outputs_[s]) {
            if (budget && !budget->claimMatch()) {
                stopped = true;
                return;
            }
            if (end >= metadata.length) matches.push_back({end - metadata.length, metadata});
        }
    };

    if (use16_) {
        const uint16_t* const trans = transitions16_.data();
        for (size_t block = 0; block < size && !stopped; block += checkStride) {
            if (budget && !budget->discoveryAllowed()) break;
            const size_t blockEnd = std::min(size, block + checkStride);
            size_t i = block;
            while (i < blockEnd) {
                const uint16_t next = trans[(state << 8) | data[i]];
                if ((next & 0x8000U) == 0) {
                    state = next;
                    ++i;
                    continue;
                }
                state = next & 0x7fffU;
                emitOutputs(state, i);
                ++i;
                if (stopped) break;
            }
            processed = i;
        }
    } else {
        const uint32_t* const trans = transitions32_.data();
        for (size_t block = 0; block < size && !stopped; block += checkStride) {
            if (budget && !budget->discoveryAllowed()) break;
            const size_t blockEnd = std::min(size, block + checkStride);
            size_t i = block;
            while (i < blockEnd) {
                const uint32_t next = trans[(state << 8) | data[i]];
                if ((next & 0x80000000U) == 0) {
                    state = next;
                    ++i;
                    continue;
                }
                state = next & 0x7fffffffU;
                emitOutputs(state, i);
                ++i;
                if (stopped) break;
            }
            processed = i;
        }
    }

    state_ = state;
    nextOffset_ = absoluteOffset + processed;
    if (bytesProcessed) *bytesProcessed = processed;
    if (matches.size() > 1) {
        std::stable_sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
            if (a.offset != b.offset) return a.offset < b.offset;
            if (a.metadata.kind != b.metadata.kind) return a.metadata.kind == PatternKind::Header;
            return a.metadata.patternId < b.metadata.patternId;
        });
    }
    return matches;
}
