#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

struct EngineBytePatch {
    const char* name;
    uint32_t rva;
    uint8_t expected[10];
    uint8_t expectedLen;
    uint8_t writeOffset;
    uint8_t replacement[4];
    uint8_t replacementLen;
};

inline bool verifyBytePatch(const uint8_t* image, size_t imageSize, const EngineBytePatch& p) {
    if (!image) return false;
    if (p.expectedLen == 0 || p.expectedLen > sizeof(p.expected)) return false;
    if (p.replacementLen == 0 || p.replacementLen > sizeof(p.replacement)) return false;
    if ((size_t)p.writeOffset + (size_t)p.replacementLen > (size_t)p.expectedLen) return false;
    if ((size_t)p.rva + (size_t)p.expectedLen > imageSize) return false;
    return std::memcmp(image + p.rva, p.expected, p.expectedLen) == 0;
}

inline bool applyBytePatch(uint8_t* image, size_t imageSize, const EngineBytePatch& p) {
    if (!verifyBytePatch(image, imageSize, p)) return false;
    std::memcpy(image + p.rva + p.writeOffset, p.replacement, p.replacementLen);
    return true;
}

inline uint32_t clampU32(uint32_t value, uint32_t lo, uint32_t hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

inline uint32_t targetPsoLoadThreads(uint32_t logicalCores) {
    return clampU32(logicalCores, 6u, 16u);
}

inline uint32_t targetProceduralInitThreads(uint32_t logicalCores) {
    return clampU32(logicalCores / 2u, 4u, 12u);
}

inline uint32_t targetMeshletThreads(uint32_t logicalCores) {
    return clampU32(logicalCores, 12u, 16u);
}

inline uint32_t targetTaskSchedulerPercent(uint32_t percent) {
    return clampU32(percent, 75u, 100u);
}

inline bool shouldElideEmptyCopySignal(bool enabled, bool isCopyQueue, bool hadPendingWork,
                                      bool hasPreviousFence, bool previousFenceMatchesCurrent,
                                      uint64_t previousCompletedValue, uint64_t previousWorkValue) {
    if (!enabled || !isCopyQueue || hadPendingWork) return false;
    if (!hasPreviousFence) return true;
    return previousFenceMatchesCurrent && previousCompletedValue >= previousWorkValue;
}

// ---- Ported guards/yield policy derived from closed-source plugin RE ----

constexpr uint32_t kUploadRecordBytes = 0x1c;

inline bool uploadCopyCountFits(uint32_t recordCount, uint32_t capacityBytes) {
    return recordCount != 0 && recordCount <= capacityBytes / kUploadRecordBytes;
}

inline bool uploadWriteCoversCopy(uint32_t writtenBytes, uint32_t recordCount) {
    return recordCount != 0 &&
           static_cast<uint64_t>(writtenBytes) >=
               static_cast<uint64_t>(recordCount) * kUploadRecordBytes;
}

struct StreamingFenceWaitState {
    uint32_t head;
    uint32_t tail;
    uint64_t arrayPtr;
    uint64_t fencePtr;
    uint64_t fenceValue;
};

inline bool isRepeatedStreamingFenceWait(const StreamingFenceWaitState& previous,
                                         uint32_t head, uint32_t tail,
                                         uint64_t arrayPtr, uint64_t fencePtr,
                                         uint64_t fenceValue) {
    return previous.fencePtr != 0 && fencePtr != 0 &&
           previous.head == head && previous.tail == tail &&
           previous.arrayPtr == arrayPtr && previous.fencePtr == fencePtr &&
           previous.fenceValue == fenceValue;
}
