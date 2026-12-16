#pragma once

#include <cstdint>

// Engine pool unit: bytes = units * 251 * 65536 (tested build multiplier 251).
constexpr uint64_t kStreamTracePoolUnitBytes = 251ull * 65536ull;
// Explicit bound for one research run; StreamTrace must be opted in via the setup GUI.
constexpr uint32_t kStreamTraceMaxRecords = 16384;

enum class StreamTraceKind : uint8_t {
    HeapCreate = 0,
    PlacedResource = 1,
    MakeResident = 2,
    Evict = 3,
    CommittedResource = 4,
    KindCount = 5
};

struct ObjectGeneration {
    uint32_t generation;
    bool reused;
};

// Monotonic per-object generation for trace attribution; zero is reserved for unknown.
inline ObjectGeneration nextObjectGeneration(uint32_t& counter, bool reused) {
    ++counter;
    if (counter == 0) ++counter;
    return {counter, reused};
}

struct StreamTraceCandidate {
    StreamTraceKind kind;
    bool success;
    bool heapDefault;
    bool streamingHeap;
    uint64_t sizeBytes;
    uint64_t poolUnitBytes;
};

inline bool isStreamingHeapSize(uint64_t sizeBytes, uint64_t poolUnitBytes) {
    return poolUnitBytes > 0 && sizeBytes >= poolUnitBytes && (sizeBytes % poolUnitBytes) == 0;
}

inline bool acceptStreamTraceEvent(bool enabled, const StreamTraceCandidate& c) {
    if (!enabled) return false;
    switch (c.kind) {
        case StreamTraceKind::HeapCreate:
            return c.success && c.heapDefault && isStreamingHeapSize(c.sizeBytes, c.poolUnitBytes);
        case StreamTraceKind::PlacedResource:
            return c.success && c.streamingHeap;
        case StreamTraceKind::MakeResident:
        case StreamTraceKind::Evict:
            return true;
        case StreamTraceKind::CommittedResource:
        default:
            return false;
    }
}

struct StreamTraceStats {
    uint32_t emitted = 0;
    uint32_t dropped = 0;
    uint32_t maxEmit = kStreamTraceMaxRecords;
    uint32_t byKind[(uint32_t)StreamTraceKind::KindCount] = {0, 0, 0, 0, 0};

    bool onEvent(bool enabled, const StreamTraceCandidate& c) {
        if (!acceptStreamTraceEvent(enabled, c)) return false;
        uint32_t kind = (uint32_t)c.kind;
        if (kind < (uint32_t)StreamTraceKind::KindCount) byKind[kind]++;
        if (emitted < maxEmit) {
            emitted++;
            return true;
        }
        dropped++;
        return false;
    }
};
