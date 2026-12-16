#pragma once

#include <cstdint>

// Memory-validation policy for the build-guarded mfmkvsrcsnk COM release
// helper. The helper is called for every smart-pointer release in the MKV
// Media Foundation source; when a pointer has already been freed, skipping the
// invalid release avoids crashing inside Release().
constexpr uint32_t kVideoGuardMemCommit = 0x1000u;
constexpr uint32_t kVideoGuardPageGuard = 0x100u;
constexpr uint32_t kVideoGuardPageMask = 0xFFu;

inline bool videoGuardPageReadable(uint32_t state, uint32_t protect) {
    if (state != kVideoGuardMemCommit) return false;
    if (protect & kVideoGuardPageGuard) return false;
    const uint32_t p = protect & kVideoGuardPageMask;
    return p == 0x02u || p == 0x04u || p == 0x08u ||
           p == 0x20u || p == 0x40u || p == 0x80u;
}

inline bool videoGuardPageExecutable(uint32_t state, uint32_t protect) {
    if (state != kVideoGuardMemCommit) return false;
    if (protect & kVideoGuardPageGuard) return false;
    const uint32_t p = protect & kVideoGuardPageMask;
    return p == 0x10u || p == 0x20u || p == 0x40u || p == 0x80u;
}

inline bool videoGuardRangeFits(uint64_t addr, uint64_t length,
                                uint64_t regionBase, uint64_t regionSize) {
    if (length == 0 || regionSize == 0) return false;
    if (addr < regionBase) return false;
    const uint64_t offset = addr - regionBase;
    if (offset >= regionSize) return false;
    return length <= regionSize - offset;
}

inline bool videoGuardShouldRelease(bool objectRangeOk, bool vtableSlotOk,
                                    bool releaseExecutable) {
    return objectRangeOk && vtableSlotOk && releaseExecutable;
}
