#pragma once

#include <cstdint>

// Supported executable: Attack on Titan 3 / A.O.T. 3 Steam build 26917873.
constexpr uint64_t kTestedAot3ExeSize = 68943792ull;
constexpr const char* kTestedAot3Sha256 = "7025ED923EE5561D4102F3BCB33739039347076D05E8F7625DA41D4D374FEE13";

inline char asciiUpperHex(char c) {
    return (c >= 'a' && c <= 'f') ? static_cast<char>(c - 'a' + 'A') : c;
}

inline bool hexEqualsIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (asciiUpperHex(*a) != asciiUpperHex(*b)) return false;
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

inline bool isSupportedGameBuild(uint64_t fileSizeBytes, const char* sha256Hex) {
    return fileSizeBytes == kTestedAot3ExeSize && sha256Hex &&
           hexEqualsIgnoreCase(sha256Hex, kTestedAot3Sha256);
}
