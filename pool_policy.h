#pragma once

#include <cstdint>

enum class PoolMode {
    Auto,
    Fixed,
    Stock
};

inline bool asciiIEquals(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

inline PoolMode parsePoolMode(const char* value, bool keyPresent) {
    if (!keyPresent) return PoolMode::Fixed;
    if (asciiIEquals(value, "auto")) return PoolMode::Auto;
    if (asciiIEquals(value, "fixed")) return PoolMode::Fixed;
    if (asciiIEquals(value, "stock")) return PoolMode::Stock;
    return PoolMode::Stock;
}

struct GpuBudgetObservation {
    bool valid;
    uint32_t budgetMiB;
    uint32_t currentUsageMiB;
};

inline GpuBudgetObservation makeBudgetObservation(bool queryOk, uint64_t budgetBytes, uint64_t usageBytes) {
    if (!queryOk || budgetBytes == 0) return {false, 0, 0};
    uint64_t budgetMiB = budgetBytes >> 20;
    uint64_t usageMiB = usageBytes >> 20;
    if (budgetMiB == 0) return {false, 0, 0};
    if (budgetMiB > 0xFFFFFFFFull) budgetMiB = 0xFFFFFFFFull;
    if (usageMiB > 0xFFFFFFFFull) usageMiB = 0xFFFFFFFFull;
    return {true, static_cast<uint32_t>(budgetMiB), static_cast<uint32_t>(usageMiB)};
}

inline uint32_t selectPoolLimit(PoolMode mode,
                                uint32_t stockLimitUnits,
                                uint32_t configuredUnits,
                                uint32_t localBudgetMiB,
                                bool budgetValid) {
    switch (mode) {
        case PoolMode::Auto: {
            const bool supportedBudget = budgetValid && localBudgetMiB >= 6144 && localBudgetMiB <= 10240;
            if (!supportedBudget) return stockLimitUnits;
            return stockLimitUnits < 128u ? stockLimitUnits : 128u;
        }
        case PoolMode::Fixed: {
            if (configuredUnits == 0) return stockLimitUnits;
            return stockLimitUnits < configuredUnits ? stockLimitUnits : configuredUnits;
        }
        case PoolMode::Stock:
        default:
            return stockLimitUnits;
    }
}

// Signed entry point for engine/config values: non-positive stock limits mean
// the engine config is not trustworthy, so fail safe and write nothing (0).
inline uint32_t selectPoolLimitSigned(int32_t stockLimitUnits,
                                      int32_t configuredUnits,
                                      PoolMode mode,
                                      uint32_t localBudgetMiB,
                                      bool budgetValid) {
    if (stockLimitUnits <= 0) return 0u;
    const uint32_t configured = configuredUnits > 0 ? static_cast<uint32_t>(configuredUnits) : 0u;
    return selectPoolLimit(mode, static_cast<uint32_t>(stockLimitUnits), configured, localBudgetMiB, budgetValid);
}
