#pragma once

#include <cstdint>

enum class PoolMode {
    Auto,
    Fixed,
    Stock
};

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
