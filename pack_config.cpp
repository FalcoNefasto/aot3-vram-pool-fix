#include "config_block.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

static bool readFile(const char* path, std::vector<unsigned char>& data) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return in.good() || in.eof();
}

static bool writeFile(const char* path, const std::vector<unsigned char>& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
    return out.good();
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: pack_config <dll> | pack_config --check <dll>\n");
        return 2;
    }
    const bool check = std::strcmp(argv[1], "--check") == 0;
    if (check && argc < 3) {
        std::fprintf(stderr, "usage: pack_config --check <dll>\n");
        return 2;
    }
    const char* path = check ? argv[2] : argv[1];
    std::vector<unsigned char> data;
    if (!readFile(path, data)) {
        std::fprintf(stderr, "pack_config: cannot read %s\n", path);
        return 1;
    }
    if (check) {
        if (data.size() < kConfigBlockBytes) {
            std::fprintf(stderr, "pack_config: file shorter than config block\n");
            return 1;
        }
        const unsigned char* tail = data.data() + (data.size() - kConfigBlockBytes);
        const char* payload = nullptr;
        uint32_t payloadLen = 0;
        if (!configValidateBlock(tail, kConfigBlockBytes, &payload, &payloadLen)) {
            std::fprintf(stderr, "pack_config: invalid embedded config block\n");
            return 1;
        }
        ConfigBlockSettings settings;
        if (!configParsePayload(payload, payloadLen, &settings)) {
            std::fprintf(stderr, "pack_config: config payload did not parse\n");
            return 1;
        }
        std::printf("config block ok (%u payload bytes)\n", payloadLen);
        return 0;
    }
    if (data.size() >= kConfigBlockBytes) {
        const unsigned char* tail = data.data() + (data.size() - kConfigBlockBytes);
        if (std::memcmp(tail, "AOT3CFG1", 8) == 0) {
            data.resize(data.size() - kConfigBlockBytes);
        }
    }
    unsigned char block[kConfigBlockBytes];
    const uint32_t payloadLen = (uint32_t)std::strlen(kConfigDefaultPayload);
    if (!configBuildBlock(block, sizeof(block), kConfigDefaultPayload, payloadLen)) {
        std::fprintf(stderr, "pack_config: failed to build default block\n");
        return 1;
    }
    data.insert(data.end(), block, block + kConfigBlockBytes);
    if (!writeFile(path, data)) {
        std::fprintf(stderr, "pack_config: cannot write %s\n", path);
        return 1;
    }
    std::printf("packed embedded config block (%u payload bytes)\n", payloadLen);
    return 0;
}
