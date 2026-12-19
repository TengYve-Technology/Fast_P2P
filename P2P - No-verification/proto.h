#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <climits>
#include <mutex>
#include <string>
#include <windows.h>
#include <nmmintrin.h>
#include <intrin.h>

inline bool utf8ToWide(const std::string& value, std::wstring& result) {
    if (value.size() > static_cast<size_t>(INT_MAX)) return false;
    if (value.empty()) {
        result.clear();
        return true;
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                            value.data(),
                                            static_cast<int>(value.size()),
                                            nullptr, 0);
    if (length <= 0) return false;
    result.resize(static_cast<size_t>(length));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                               static_cast<int>(value.size()), &result[0],
                               length) == length;
}

inline FILE* openUtf8File(const std::string& path, const wchar_t* mode) {
    std::wstring widePath;
    if (!utf8ToWide(path, widePath)) return nullptr;
    return _wfopen(widePath.c_str(), mode);
}

inline bool removeUtf8File(const std::string& path) {
    std::wstring widePath;
    return utf8ToWide(path, widePath) && _wremove(widePath.c_str()) == 0;
}

#pragma pack(push, 1)
struct Handshake {
    uint64_t fileSize;
    uint64_t fileFingerprint;
    uint64_t chunkSize;
    uint32_t chunkCount;
    uint32_t workerCount;
    uint32_t nameLen;
};
struct BlockHeader {
    uint32_t blockIndex;
    uint64_t blockLen;
};
#pragma pack(pop)

static const uint8_t STATUS_OK       = 0;
static const uint8_t STATUS_CRC_FAIL = 1;
static const uint8_t STATUS_LEN_BAD  = 2;
static const uint8_t STATUS_IO_FAIL  = 3;
static const uint8_t STATUS_REJECT   = 4;
static const uint8_t STATUS_DONE     = 0xFF;

static const int MAX_RETRY = 5;
static const uint32_t MAX_WORKER_CONNS = 64;

// ===== 编译期开关 =====
// 缓存大小
static const size_t TRANSFER_BUFFER_SIZE = 8 * 1024 * 1024;

// 是否启用 CRC 校验。两端必须同时为 true 或同时为 false。
static const bool ENABLE_CRC = false;

// 分块目标大小 10MB，块数上限 16384（支持 160GB 文件）
static const uint64_t TARGET_CHUNK_SIZE = 10ULL * 1024 * 1024;
static const uint32_t MAX_CHUNK_COUNT   = 16384;

static const size_t WORKER_QUEUE_DEPTH = 8;
static const int MAX_INFLIGHT_PER_WORKER = 8;

static uint32_t crc32c_table[256];
static bool g_has_sse42 = false;
static std::once_flag crc32_init_once;

static void crc32_init() {
    std::call_once(crc32_init_once, [] {
        int info[4] = {};
        __cpuid(info, 1);
        g_has_sse42 = (info[2] & (1 << 20)) != 0;   // ECX bit 20 = SSE4.2

        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
            crc32c_table[i] = c;
        }
    });
}

static uint32_t crc32_update(uint32_t state, const uint8_t* data, size_t len) {
    crc32_init();
    uint32_t c = state;

    if (g_has_sse42) {
        while (len >= 8) {
            uint64_t v;
            std::memcpy(&v, data, 8);
            c = static_cast<uint32_t>(_mm_crc32_u64(c, v));
            data += 8;
            len -= 8;
        }
        while (len--) {
            c = _mm_crc32_u8(c, *data++);
        }
        return c;
    }

    while (len--) c = crc32c_table[(c ^ *data++) & 0xFF] ^ (c >> 8);
    return c;
}

static uint32_t crc32_buf(const uint8_t* data, size_t len) {
    uint32_t c = crc32_update(0xFFFFFFFFu, data, len);
    return c ^ 0xFFFFFFFFu;
}