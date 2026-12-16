#pragma once

constexpr float kLodScaleDefault = 1.0f;
constexpr float kLodScaleMin = 0.5f;
constexpr float kLodScaleMax = 2.0f;

inline float clampLodScale(float value) {
    if (!(value > 0.0f)) return kLodScaleDefault;
    if (value < kLodScaleMin) return kLodScaleMin;
    if (value > kLodScaleMax) return kLodScaleMax;
    return value;
}

inline bool lodIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Locale-independent decimal parser; accepts only plain positive decimals.
inline float parseLodScale(const char* text) {
    if (!text) return kLodScaleDefault;
    const char* p = text;
    while (lodIsSpace(*p)) ++p;
    bool negative = false;
    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        ++p;
    }
    float value = 0.0f;
    bool digits = false;
    while (*p >= '0' && *p <= '9') {
        value = value * 10.0f + (float)(*p - '0');
        ++p;
        digits = true;
    }
    if (*p == '.') {
        ++p;
        float scale = 0.1f;
        while (*p >= '0' && *p <= '9') {
            value += (float)(*p - '0') * scale;
            scale *= 0.1f;
            ++p;
            digits = true;
        }
    }
    while (lodIsSpace(*p)) ++p;
    if (!digits || *p != 0) return kLodScaleDefault;
    if (negative) value = -value;
    if (!(value > 0.0f)) return kLodScaleDefault;
    return clampLodScale(value);
}

inline bool isLodScaleActive(float value) {
    return value > kLodScaleDefault + 0.0001f || value < kLodScaleDefault - 0.0001f;
}
