#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "ini_bool.h"
#include "pool_policy.h"
#include "lod_policy.h"

constexpr uint32_t kConfigBlockBytes = 4096;
constexpr uint32_t kConfigHeaderBytes = 24;
constexpr uint32_t kConfigMaxPayload = kConfigBlockBytes - kConfigHeaderBytes;
constexpr uint32_t kConfigFormatVersion = 1;

inline constexpr const char kConfigDefaultPayload[] =
    "Enabled=true\n"
    "Mode=high_large\n"
    "Priority=high\n"
    "MinHeapMB=192\n"
    "MaxHeapMB=4096\n"
    "LogSetPriority=true\n"
    "LogCreate=true\n"
    "LogResources=false\n"
    "LogFlush=true\n"
    "ForcePriority=false\n"
    "MaxStreamChunks=-1\n"
    "StreamTrace=false\n"
    "Telemetry=true\n"
    "GpuVramGB=0\n"
    "PoolMode=auto\n"
    "PoolInitialUnits=0\n"
    "PoolChunkUnits=0\n"
    "PoolLimitUnits=128\n"
    "UploadBoundsGuard=true\n"
    "UploadBatchSubmit=false\n"
    "VideoReleaseGuard=false\n"
    "StreamingFenceYield=true\n"
    "LoaderPriorityBoost=true\n"
    "WorkerThreadUnlock=false\n"
    "ElideEmptyCopySignals=false\n"
    "LodDistanceScale=1.0\n";

struct ConfigBlockSettings {
    int enabled;
    char mode[32];
    char priority[32];
    uint32_t minHeapMB;
    uint32_t maxHeapMB;
    int logSetPriority;
    int logCreate;
    int logResources;
    int logFlush;
    int forcePriority;
    int maxStreamChunks;
    int streamTrace;
    int telemetry;
    uint32_t gpuVramGB;
    PoolMode poolMode;
    uint32_t poolInitialUnits;
    uint32_t poolChunkUnits;
    uint32_t poolLimitUnits;
    int uploadBoundsGuard;
    int uploadBatchSubmit;
    int videoReleaseGuard;
    int streamingFenceYield;
    int loaderPriorityBoost;
    int workerThreadUnlock;
    int elideEmptyCopySignals;
    float lodDistanceScale;
};

inline uint32_t configCrc32(const uint8_t* data, size_t len) {
    if (!data && len) return 0;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

inline uint32_t configReadU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline void configWriteU32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

inline bool configBuildBlock(uint8_t* out, size_t outLen, const char* payload, uint32_t payloadLen) {
    if (!out || outLen < kConfigBlockBytes || !payload || payloadLen > kConfigMaxPayload) return false;
    memset(out, 0, kConfigBlockBytes);
    memcpy(out, "AOT3CFG1", 8);
    configWriteU32(out + 8, kConfigFormatVersion);
    configWriteU32(out + 12, payloadLen);
    configWriteU32(out + 16, configCrc32((const uint8_t*)payload, payloadLen));
    configWriteU32(out + 20, 0);
    memcpy(out + kConfigHeaderBytes, payload, payloadLen);
    return true;
}

inline bool configValidateBlock(const uint8_t* block, size_t blockLen, const char** payloadOut, uint32_t* payloadLenOut) {
    if (payloadOut) *payloadOut = nullptr;
    if (payloadLenOut) *payloadLenOut = 0;
    if (!block || blockLen < kConfigBlockBytes) return false;
    if (memcmp(block, "AOT3CFG1", 8) != 0) return false;
    if (configReadU32(block + 8) != kConfigFormatVersion) return false;
    const uint32_t len = configReadU32(block + 12);
    if (len > kConfigMaxPayload) return false;
    if (configReadU32(block + 20) != 0) return false;
    if (configCrc32(block + kConfigHeaderBytes, len) != configReadU32(block + 16)) return false;
    if (payloadOut) *payloadOut = (const char*)(block + kConfigHeaderBytes);
    if (payloadLenOut) *payloadLenOut = len;
    return true;
}

inline void configSetDefaults(ConfigBlockSettings* s) {
    if (!s) return;
    s->enabled = 1;
    memset(s->mode, 0, sizeof(s->mode));
    memcpy(s->mode, "high_large", 10);
    memset(s->priority, 0, sizeof(s->priority));
    memcpy(s->priority, "high", 4);
    s->minHeapMB = 192;
    s->maxHeapMB = 4096;
    s->logSetPriority = 1;
    s->logCreate = 1;
    s->logResources = 0;
    s->logFlush = 1;
    s->forcePriority = 0;
    s->maxStreamChunks = -1;
    s->streamTrace = 0;
    s->telemetry = 1;
    s->gpuVramGB = 0;
    s->poolMode = PoolMode::Auto;
    s->poolInitialUnits = 0;
    s->poolChunkUnits = 0;
    s->poolLimitUnits = 128;
    s->uploadBoundsGuard = 1;
    s->uploadBatchSubmit = 0;
    s->videoReleaseGuard = 0;
    s->streamingFenceYield = 1;
    s->loaderPriorityBoost = 1;
    s->workerThreadUnlock = 0;
    s->elideEmptyCopySignals = 0;
    s->lodDistanceScale = kLodScaleDefault;
}

inline char* configTrim(char* p) {
    while (*p == ' ' || *p == '\t' || *p == '\r') ++p;
    char* end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    *end = 0;
    return p;
}

inline bool configParseDecimal(const char* text, int64_t minValue, int64_t maxValue, int64_t* out) {
    if (!text || !*text || !out) return false;
    const char* p = text;
    bool negative = false;
    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        ++p;
    }
    if (!*p) return false;
    uint64_t value = 0;
    const uint64_t limit = negative ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
    while (*p) {
        if (*p < '0' || *p > '9') return false;
        const uint64_t digit = (uint64_t)(*p - '0');
        if (value > (limit - digit) / 10ULL) return false;
        value = value * 10ULL + digit;
        ++p;
    }
    const int64_t signedValue = negative && value == (uint64_t)INT64_MAX + 1ULL
        ? INT64_MIN : (negative ? -(int64_t)value : (int64_t)value);
    if (signedValue < minValue || signedValue > maxValue) return false;
    *out = signedValue;
    return true;
}

inline int configParseBoolValue(const char* value, int current) {
    return parseIniBool(value, current != 0) ? 1 : 0;
}

inline void configParseU32Value(const char* value, uint32_t* dst) {
    int64_t parsed = 0;
    if (dst && configParseDecimal(value, 0, 0xFFFFFFFFLL, &parsed)) *dst = (uint32_t)parsed;
}

inline void configParseI32Value(const char* value, int* dst) {
    int64_t parsed = 0;
    if (dst && configParseDecimal(value, -2147483648LL, 2147483647LL, &parsed)) *dst = (int)parsed;
}

inline void configCopyText(char* dst, size_t cap, const char* value) {
    if (!dst || cap == 0 || !value || !*value) return;
    const size_t n = strlen(value);
    const size_t copyLen = n < cap - 1 ? n : cap - 1;
    memcpy(dst, value, copyLen);
    dst[copyLen] = 0;
}

inline void configApplyKey(const char* key, const char* value, ConfigBlockSettings* s) {
    if (iniAsciiEqualsIgnoreCase(key, "Enabled")) s->enabled = configParseBoolValue(value, s->enabled);
    else if (iniAsciiEqualsIgnoreCase(key, "Mode")) configCopyText(s->mode, sizeof(s->mode), value);
    else if (iniAsciiEqualsIgnoreCase(key, "Priority")) configCopyText(s->priority, sizeof(s->priority), value);
    else if (iniAsciiEqualsIgnoreCase(key, "MinHeapMB")) configParseU32Value(value, &s->minHeapMB);
    else if (iniAsciiEqualsIgnoreCase(key, "MaxHeapMB")) configParseU32Value(value, &s->maxHeapMB);
    else if (iniAsciiEqualsIgnoreCase(key, "LogSetPriority")) s->logSetPriority = configParseBoolValue(value, s->logSetPriority);
    else if (iniAsciiEqualsIgnoreCase(key, "LogCreate")) s->logCreate = configParseBoolValue(value, s->logCreate);
    else if (iniAsciiEqualsIgnoreCase(key, "LogResources")) s->logResources = configParseBoolValue(value, s->logResources);
    else if (iniAsciiEqualsIgnoreCase(key, "LogFlush")) s->logFlush = configParseBoolValue(value, s->logFlush);
    else if (iniAsciiEqualsIgnoreCase(key, "ForcePriority")) s->forcePriority = configParseBoolValue(value, s->forcePriority);
    else if (iniAsciiEqualsIgnoreCase(key, "MaxStreamChunks")) configParseI32Value(value, &s->maxStreamChunks);
    else if (iniAsciiEqualsIgnoreCase(key, "StreamTrace")) s->streamTrace = configParseBoolValue(value, s->streamTrace);
    else if (iniAsciiEqualsIgnoreCase(key, "Telemetry")) s->telemetry = configParseBoolValue(value, s->telemetry);
    else if (iniAsciiEqualsIgnoreCase(key, "GpuVramGB")) configParseU32Value(value, &s->gpuVramGB);
    else if (iniAsciiEqualsIgnoreCase(key, "PoolMode")) {
        if (asciiIEquals(value, "auto")) s->poolMode = PoolMode::Auto;
        else if (asciiIEquals(value, "fixed")) s->poolMode = PoolMode::Fixed;
        else if (asciiIEquals(value, "stock")) s->poolMode = PoolMode::Stock;
    }
    else if (iniAsciiEqualsIgnoreCase(key, "PoolInitialUnits")) configParseU32Value(value, &s->poolInitialUnits);
    else if (iniAsciiEqualsIgnoreCase(key, "PoolChunkUnits")) configParseU32Value(value, &s->poolChunkUnits);
    else if (iniAsciiEqualsIgnoreCase(key, "PoolLimitUnits")) configParseU32Value(value, &s->poolLimitUnits);
    else if (iniAsciiEqualsIgnoreCase(key, "UploadBoundsGuard")) s->uploadBoundsGuard = configParseBoolValue(value, s->uploadBoundsGuard);
    else if (iniAsciiEqualsIgnoreCase(key, "UploadBatchSubmit")) s->uploadBatchSubmit = configParseBoolValue(value, s->uploadBatchSubmit);
    else if (iniAsciiEqualsIgnoreCase(key, "VideoReleaseGuard")) s->videoReleaseGuard = configParseBoolValue(value, s->videoReleaseGuard);
    else if (iniAsciiEqualsIgnoreCase(key, "StreamingFenceYield")) s->streamingFenceYield = configParseBoolValue(value, s->streamingFenceYield);
    else if (iniAsciiEqualsIgnoreCase(key, "LoaderPriorityBoost")) s->loaderPriorityBoost = configParseBoolValue(value, s->loaderPriorityBoost);
    else if (iniAsciiEqualsIgnoreCase(key, "WorkerThreadUnlock")) s->workerThreadUnlock = configParseBoolValue(value, s->workerThreadUnlock);
    else if (iniAsciiEqualsIgnoreCase(key, "ElideEmptyCopySignals")) s->elideEmptyCopySignals = configParseBoolValue(value, s->elideEmptyCopySignals);
    else if (iniAsciiEqualsIgnoreCase(key, "LodDistanceScale")) s->lodDistanceScale = parseLodScale(value);
}

inline bool configParsePayload(const char* payload, uint32_t payloadLen, ConfigBlockSettings* s) {
    if (!s) return false;
    configSetDefaults(s);
    if (!payload) return payloadLen == 0;
    if (payloadLen > kConfigMaxPayload) return false;
    if (payloadLen == 0) return true;
    char buf[kConfigMaxPayload + 1];
    memcpy(buf, payload, payloadLen);
    buf[payloadLen] = 0;
    size_t pos = 0;
    while (pos < payloadLen) {
        const size_t lineStart = pos;
        while (pos < payloadLen && buf[pos] != '\n') ++pos;
        const size_t lineEnd = pos;
        if (pos < payloadLen && buf[pos] == '\n') ++pos;
        buf[lineEnd] = 0;
        char* line = configTrim(buf + lineStart);
        if (!*line || *line == ';' || *line == '#') continue;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = configTrim(line);
        char* value = configTrim(eq + 1);
        configApplyKey(key, value, s);
    }
    return true;
}
