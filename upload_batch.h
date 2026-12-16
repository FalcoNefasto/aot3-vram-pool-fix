#pragma once

#include <cstdint>

// Conservative policy for batching D3D12 command-stream upload submissions
// (opcode 0: ExecuteCommandLists(1) + Signal). Consecutive submissions may be
// merged only when their fence values strictly increase (same queue/fence is
// guaranteed by running inside one command-stream slot with one context).
constexpr uint32_t kUploadBatchCommandBytes = 20;
constexpr uint32_t kUploadBatchChunkMax = 64;

inline bool uploadBatchFenceAdvances(bool hasPrevious, uint64_t previous, uint64_t next) {
    return !hasPrevious || next > previous;
}

inline bool uploadBatchWorthwhile(uint32_t commandCount) {
    return commandCount >= 2;
}

inline uint32_t uploadBatchChunkCount(uint32_t remaining, uint32_t maxChunk) {
    if (remaining == 0 || maxChunk == 0) return 0;
    return remaining < maxChunk ? remaining : maxChunk;
}
