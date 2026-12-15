#pragma once

#include <cstdint>

enum class PoolMode {
    Auto,
    Fixed,
    Stock
};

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
