#pragma once

#include <cstddef>

inline bool iniAsciiEqualsIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

inline bool parseIniBool(const char* value, bool defaultValue) {
    if (!value) return defaultValue;
    char buf[16];
    size_t n = 0;
    while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') ++value;
    while (*value && *value != ' ' && *value != '\t' && *value != '\r' && *value != '\n') {
        if (n + 1 < sizeof(buf)) buf[n++] = *value;
        else return defaultValue;
        ++value;
    }
    while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') ++value;
    if (*value != 0) return defaultValue;
    buf[n] = 0;
    if (iniAsciiEqualsIgnoreCase(buf, "true") || iniAsciiEqualsIgnoreCase(buf, "yes") ||
        iniAsciiEqualsIgnoreCase(buf, "on") || iniAsciiEqualsIgnoreCase(buf, "1")) return true;
    if (iniAsciiEqualsIgnoreCase(buf, "false") || iniAsciiEqualsIgnoreCase(buf, "no") ||
        iniAsciiEqualsIgnoreCase(buf, "off") || iniAsciiEqualsIgnoreCase(buf, "0")) return false;
    return defaultValue;
}
