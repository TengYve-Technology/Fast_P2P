#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstring>
#include <functional>
#include <chrono>
#include <io.h>
#include "proto.h"
#include "p2p_log.h"

namespace recv_ns {

static bool recvAll(SOCKET s, char* buf, int len) {
    int got = 0;
    while (got < len) {
        int n = recv(s, buf + got, len - got, 0);
        if (n <= 0) return false;
        got += n;
    }
    return true;
}
static bool sendAll(SOCKET s, const char* buf, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(s, buf + sent, len - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

static void tuneRecvSocket(SOCKET s) {
    int buf = TRANSFER_BUFFER_SIZE;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char*)&buf, sizeof(buf));
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nodelay, sizeof(nodelay));
}

static SOCKET acceptWhileRunning(SOCKET listenSock, std::atomic<bool>* running,
                                  std::string* outIp = nullptr) {
    while (!running || running->load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenSock, &readSet);
        timeval timeout{};
        timeout.tv_usec = 250000;
        int ready = select(0, &readSet, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) return INVALID_SOCKET;
        if (ready > 0) {
            sockaddr_in clientAddr{};
            int clientLen = sizeof(clientAddr);
            SOCKET s = accept(listenSock, (sockaddr*)&clientAddr, &clientLen);
            if (s != INVALID_SOCKET && outIp) {
                char ipBuf[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf)))
                    *outIp = ipBuf;
            }
            return s;
        }
    }
    WSASetLastError(WSAESHUTDOWN);
    return INVALID_SOCKET;
}

static std::string sanitizeFileName(const std::string& name) {
    std::string out;
    for (char c : name) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            out.push_back('_');
        else
            out.push_back(c);
    }
    if (out.empty()) out = "received.bin";
    return out;
}

#pragma pack(push, 1)
struct ResumeMetaHeader {
    char magic[8];
    uint64_t fileSize;
    uint64_t fileFingerprint;
    uint64_t chunkSize;
    uint32_t chunkCount;
    uint32_t nameLen;
};
#pragma pack(pop)

static bool saveResumeState(const std::string& metaPath, const Handshake& hs,
                            const std::string& fileName,
                            const std::vector<uint8_t>& bitmap) {
    const std::string tempPath = metaPath + ".tmp";
    FILE* fp = openUtf8File(tempPath, L"wb");
    if (!fp) return false;
    ResumeMetaHeader header{};
    std::memcpy(header.magic, "P2PMETA3", sizeof(header.magic));
    header.fileSize = hs.fileSize;
    header.fileFingerprint = hs.fileFingerprint;
    header.chunkSize = hs.chunkSize;
    header.chunkCount = hs.chunkCount;
    header.nameLen = static_cast<uint32_t>(fileName.size());
    bool ok = fwrite(&header, sizeof(header), 1, fp) == 1 &&
              fwrite(fileName.data(), 1, fileName.size(), fp) == fileName.size();
    if (ok && !bitmap.empty())
        ok = fwrite(bitmap.data(), 1, bitmap.size(), fp) == bitmap.size();
    if (ok) ok = fflush(fp) == 0;
    if (fclose(fp) != 0) ok = false;
    if (!ok) { removeUtf8File(tempPath); return false; }
    std::wstring wideTempPath, wideMetaPath;
    if (!utf8ToWide(tempPath, wideTempPath) ||
        !utf8ToWide(metaPath, wideMetaPath) ||
        !MoveFileExW(wideTempPath.c_str(), wideMetaPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        removeUtf8File(tempPath);
        return false;
    }
    return true;
}

static bool loadResumeState(const std::string& metaPath, const Handshake& hs,
                            const std::string& fileName,
                            std::vector<uint8_t>& bitmap) {
    FILE* fp = openUtf8File(metaPath, L"rb");
    if (!fp) return false;
    ResumeMetaHeader header{};
    bool ok = fread(&header, sizeof(header), 1, fp) == 1 &&
              std::memcmp(header.magic, "P2PMETA3", sizeof(header.magic)) == 0 &&
              header.fileSize == hs.fileSize &&
              header.fileFingerprint == hs.fileFingerprint &&
              header.chunkSize == hs.chunkSize &&
              header.chunkCount == hs.chunkCount &&
              header.nameLen == fileName.size() &&
              header.nameLen <= 4096;
    const size_t bitmapSize = (static_cast<size_t>(hs.chunkCount) + 7) / 8;
    if (ok) {
        std::string storedName(header.nameLen, '\0');
        ok = fread(&storedName[0], 1, storedName.size(), fp) == storedName.size() &&
             storedName == fileName;
    }
    if (ok) {
        bitmap.assign(bitmapSize, 0);
        if (!bitmap.empty())
            ok = fread(bitmap.data(), 1, bitmap.size(), fp) == bitmap.size();
        if (ok && fgetc(fp) != EOF) ok = false;
    }
    fclose(fp);
    if (!ok) bitmap.clear();
    return ok;
}

static uint64_t expectedBlockLength(const Handshake& hs, uint32_t index) {
    const uint64_t offset = static_cast<uint64_t>(index) * hs.chunkSize;
    if (offset >= hs.fileSize) return 0;
    const uint64_t remain = hs.fileSize - offset;
    return remain < hs.chunkSize ? remain : hs.chunkSize;
}
static bool bitmapContains(const std::vector<uint8_t>& bitmap, uint32_t index) {
    return (bitmap[index / 8] & static_cast<uint8_t>(1u << (index % 8))) != 0;
}
static void setBitmapBit(std::vector<uint8_t>& bitmap, uint32_t index, bool value) {
    const uint8_t mask = static_cast<uint8_t>(1u << (index % 8));
    if (value) bitmap[index / 8] |= mask;
    else bitmap[index / 8] &= static_cast<uint8_t>(~mask);
}
static uint64_t countReceivedBytes(const Handshake& hs,
                                  const std::vector<uint8_t>& bitmap) {
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < hs.chunkCount; ++i)
        if (bitmapContains(bitmap, i)) bytes += expectedBlockLength(hs, i);
    return bytes;
}

static bool finalizeReceivedFile(const std::string& partPath,
                                 const std::string& outPath,
                                 std::string& finalPath) {
    std::wstring widePartPath, wideOutPath;
    if (!utf8ToWide(partPath, widePartPath) ||
        !utf8ToWide(outPath, wideOutPath)) {
        SetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return false;
    }
    if (MoveFileExW(widePartPath.c_str(), wideOutPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        finalPath = outPath;
        return true;
    }
    DWORD error = GetLastError();
    if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)
        return false;
    const size_t separator = outPath.find_last_of("\\/");
    size_t extension = outPath.find_last_of('.');
    if (extension == std::string::npos ||
        (separator != std::string::npos && extension < separator))
        extension = outPath.size();
    const std::string base = outPath.substr(0, extension);
    const std::string suffix = outPath.substr(extension);
    for (unsigned int index = 1; index <= 100; ++index) {
        const std::string tag = index == 1
            ? " (received)"
            : " (received " + std::to_string(index) + ")";
        const std::string candidate = base + tag + suffix;
        std::wstring wideCandidate;
        if (utf8ToWide(candidate, wideCandidate) &&
            MoveFileExW(widePartPath.c_str(), wideCandidate.c_str(),
                        MOVEFILE_WRITE_THROUGH)) {
            finalPath = candidate;
            return true;
        }
        error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
            break;
    }
    SetLastError(error);
    return false;
}

struct ReceiveProgressReporter {
    uint64_t initialBytes;
    uint64_t total;
    std::vector<uint64_t> workerTotals;
    std::vector<uint64_t> workerCompleted;
    std::vector<uint64_t> workerInFlight;
    std::function<void(uint64_t, uint64_t,
                       const std::vector<uint64_t>&,
                       const std::vector<uint64_t>&)> callback;
    std::mutex mutex;
    std::chrono::steady_clock::time_point lastCallbackUpdate{};

    ReceiveProgressReporter(
        uint64_t initial, uint64_t fileSize, std::vector<uint64_t> perWorkerTotals,
        std::function<void(uint64_t, uint64_t,
                           const std::vector<uint64_t>&,
                           const std::vector<uint64_t>&)> onProgress)
        : initialBytes(initial), total(fileSize),
          workerTotals(std::move(perWorkerTotals)),
          workerCompleted(workerTotals.size(), 0),
          workerInFlight(workerTotals.size(), 0),
          callback(std::move(onProgress)) {}

    uint64_t currentBytesLocked() const {
        uint64_t current = initialBytes;
        for (size_t i = 0; i < workerCompleted.size(); ++i)
            current += workerCompleted[i] + workerInFlight[i];
        return (std::min)(current, total);
    }

    void reportLocked(bool force) {
        const auto now = std::chrono::steady_clock::now();
        if (!callback || (!force &&
            lastCallbackUpdate.time_since_epoch().count() != 0 &&
            now - lastCallbackUpdate < std::chrono::milliseconds(250)))
            return;
        lastCallbackUpdate = now;
        std::vector<uint64_t> threadBytes(workerCompleted.size());
        for (size_t i = 0; i < threadBytes.size(); ++i)
            threadBytes[i] = workerCompleted[i] + workerInFlight[i];
        callback(currentBytesLocked(), total, threadBytes, workerTotals);
    }

    void report(bool force = false) {
        std::lock_guard<std::mutex> lock(mutex);
        reportLocked(force);
    }

    void setInFlight(uint32_t workerIndex, uint64_t bytes) {
        static constexpr uint64_t GRANULARITY = 256 * 1024;
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t previous = workerInFlight[workerIndex];
        if (bytes == 0 || bytes < previous || bytes - previous >= GRANULARITY) {
            workerInFlight[workerIndex] = bytes;
            reportLocked(false);
        }
    }

    void complete(uint32_t workerIndex, uint64_t bytes) {
        std::lock_guard<std::mutex> lock(mutex);
        workerCompleted[workerIndex] += bytes;
        workerInFlight[workerIndex] = 0;
        reportLocked(false);
    }

    void clearInFlight(uint32_t workerIndex) {
        std::lock_guard<std::mutex> lock(mutex);
        workerInFlight[workerIndex] = 0;
        reportLocked(false);
    }
};

struct RecvWorkerCtx {
    SOCKET s;
    uint32_t workerIndex;
    Handshake handshake;
    std::string partPath;
    std::string metaPath;
    std::string fileName;
    std::vector<uint8_t>* bitmap;
    std::mutex* bitmapMutex;
    std::mutex* progressMutex;
    std::chrono::steady_clock::time_point* lastProgressUpdate;
    std::atomic<uint64_t>* receivedBytes;
    ReceiveProgressReporter* progress;
    std::atomic<bool>* failed;
};

static void recvWorkerThread(RecvWorkerCtx ctx) {
    FILE* fp = openUtf8File(ctx.partPath, L"r+b");
    if (!fp) {
        p2p_log::logf("recv", "[recv] fopen worker output failed: %s\n", ctx.partPath.c_str());
        ctx.failed->store(true);
        return;
    }
    std::vector<uint8_t> buf(TRANSFER_BUFFER_SIZE);
    int dirtyBlocks = 0;
    auto lastMetaSave = std::chrono::steady_clock::now();

    while (!ctx.failed->load()) {
        BlockHeader hdr;
        if (!recvAll(ctx.s, (char*)&hdr, sizeof(hdr))) break;
        if (hdr.blockIndex >= ctx.handshake.chunkCount ||
            hdr.blockLen != expectedBlockLength(ctx.handshake, static_cast<uint32_t>(hdr.blockIndex))) {
            uint8_t st = STATUS_LEN_BAD;
            sendAll(ctx.s, (char*)&st, 1);
            ctx.failed->store(true);
            break;
        }
        const uint64_t offset = hdr.blockIndex * ctx.handshake.chunkSize;
        if (_fseeki64(fp, static_cast<long long>(offset), SEEK_SET) != 0) {
            uint8_t st = STATUS_IO_FAIL;
            sendAll(ctx.s, (char*)&st, 1);
            ctx.failed->store(true);
            break;
        }
        uint64_t remaining = hdr.blockLen;
        uint64_t blockBytesReceived = 0;
        uint32_t crcState = 0xFFFFFFFFu;
        bool ioOk = true;
        while (remaining > 0) {
            const int amount = static_cast<int>(
                remaining < buf.size() ? remaining : buf.size());
            if (!recvAll(ctx.s, reinterpret_cast<char*>(buf.data()), amount)) {
                ioOk = false; break;
            }
            crcState = crc32_update(crcState, buf.data(), static_cast<size_t>(amount));
            if (fwrite(buf.data(), 1, static_cast<size_t>(amount), fp) !=
                static_cast<size_t>(amount)) {
                ioOk = false; break;
            }
            remaining -= static_cast<uint64_t>(amount);
            blockBytesReceived += static_cast<uint64_t>(amount);
            ctx.progress->setInFlight(ctx.workerIndex, blockBytesReceived);
        }
        uint32_t expectedCrc = 0;
        if (ioOk &&
            !recvAll(ctx.s, reinterpret_cast<char*>(&expectedCrc), sizeof(expectedCrc)))
            ioOk = false;
        if (!ioOk) {
            ctx.progress->clearInFlight(ctx.workerIndex);
            uint8_t st = STATUS_IO_FAIL;
            sendAll(ctx.s, reinterpret_cast<const char*>(&st), 1);
            ctx.failed->store(true);
            break;
        }
        if ((crcState ^ 0xFFFFFFFFu) != expectedCrc) {
            ctx.progress->clearInFlight(ctx.workerIndex);
            uint8_t st = STATUS_CRC_FAIL;
            if (!sendAll(ctx.s, reinterpret_cast<const char*>(&st), 1))
                ctx.failed->store(true);
            continue;
        }
        if (fflush(fp) != 0) {
            ctx.progress->clearInFlight(ctx.workerIndex);
            uint8_t st = STATUS_IO_FAIL;
            sendAll(ctx.s, (char*)&st, 1);
            ctx.failed->store(true);
            break;
        }
        bool alreadyReceived;
        {
            std::lock_guard<std::mutex> lock(*ctx.bitmapMutex);
            alreadyReceived = bitmapContains(*ctx.bitmap, static_cast<uint32_t>(hdr.blockIndex));
            if (!alreadyReceived) {
                setBitmapBit(*ctx.bitmap, static_cast<uint32_t>(hdr.blockIndex), true);
                ++dirtyBlocks;
                const auto now = std::chrono::steady_clock::now();
                if (dirtyBlocks >= 256 ||
                    now - lastMetaSave >= std::chrono::seconds(2)) {
                    if (!saveResumeState(ctx.metaPath, ctx.handshake, ctx.fileName, *ctx.bitmap)) {
                        setBitmapBit(*ctx.bitmap, static_cast<uint32_t>(hdr.blockIndex), false);
                        ctx.progress->clearInFlight(ctx.workerIndex);
                        uint8_t st = STATUS_IO_FAIL;
                        sendAll(ctx.s, (char*)&st, 1);
                        ctx.failed->store(true);
                        break;
                    }
                    dirtyBlocks = 0;
                    lastMetaSave = now;
                }
            }
        }
        if (!alreadyReceived) {
            ctx.receivedBytes->fetch_add(hdr.blockLen);
            ctx.progress->complete(ctx.workerIndex, hdr.blockLen);
            std::lock_guard<std::mutex> progressLock(*ctx.progressMutex);
            const auto now = std::chrono::steady_clock::now();
            const uint64_t current = ctx.receivedBytes->load();
            if (now - *ctx.lastProgressUpdate >= std::chrono::milliseconds(200) ||
                current >= ctx.handshake.fileSize) {
                p2p_log::progressf("[recv]", current, ctx.handshake.fileSize);
                *ctx.lastProgressUpdate = now;
            }
        } else {
            ctx.progress->clearInFlight(ctx.workerIndex);
        }
        uint8_t st = STATUS_OK;
        if (!sendAll(ctx.s, (char*)&st, 1)) { ctx.failed->store(true); break; }
    }
    fflush(fp);
    fclose(fp);
}

inline int recv_run(int port, const char* outDir,
                    std::atomic<bool>* running = nullptr,
                    const std::function<void(bool)>& onListening = {},
                    uint64_t* elapsedNsOut = nullptr,
                    const std::function<bool(const std::string& fromIp,
                                             const std::string& fileName,
                                             uint64_t fileSize)>& onConfirm = {},
                    const std::function<void(uint64_t, uint64_t,
                                             const std::vector<uint64_t>&,
                                             const std::vector<uint64_t>&)>& onProgress = {}) {
    if (elapsedNsOut) *elapsedNsOut = 0;
    struct ListeningStateReset {
        const std::function<void(bool)>& callback;
        ~ListeningStateReset() { if (callback) callback(false); }
    } listeningStateReset{onListening};

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        p2p_log::logf("recv", "[recv] WSAStartup failed\n");
        return 1;
    }
    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        p2p_log::logf("recv", "[recv] socket failed\n");
        WSACleanup();
        return 1;
    }
    int opt = 1;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((u_short)port);
    if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        p2p_log::logf("recv", "[recv] bind failed: %d\n", WSAGetLastError());
        closesocket(listenSock); WSACleanup(); return 1;
    }
    if (listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        p2p_log::logf("recv", "[recv] listen failed: %d\n", WSAGetLastError());
        closesocket(listenSock); WSACleanup(); return 1;
    }
    p2p_log::logf("recv", "[recv] listening on %d; connection count is selected by sender\n", port);
    if (onListening) onListening(true);

    std::string firstClientIp;
    SOCKET first = acceptWhileRunning(listenSock, running, &firstClientIp);
    if (first == INVALID_SOCKET) {
        if (running && !running->load()) {
            closesocket(listenSock); WSACleanup(); return 3;
        }
        p2p_log::logf("recv", "[recv] accept first failed: %d\n", WSAGetLastError());
        closesocket(listenSock); WSACleanup(); return 1;
    }
    tuneRecvSocket(first);

    const auto transferStart = std::chrono::steady_clock::now();
    Handshake hs;
    if (!recvAll(first, (char*)&hs, sizeof(hs))) {
        p2p_log::logf("recv", "[recv] recv handshake failed\n");
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }
    if (hs.nameLen == 0 || hs.nameLen > 4096) {
        p2p_log::logf("recv", "[recv] invalid nameLen %u\n", hs.nameLen);
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }
    if (hs.chunkSize == 0 || hs.fileSize > static_cast<uint64_t>(INT64_MAX)) {
        p2p_log::logf("recv", "[recv] invalid file size or chunk size\n");
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }
    uint64_t expectedChunks = hs.fileSize / hs.chunkSize +
                              (hs.fileSize % hs.chunkSize != 0 ? 1 : 0);
    if (hs.chunkCount != expectedChunks || hs.chunkCount > MAX_CHUNK_COUNT ||
        hs.workerCount == 0 || hs.workerCount > MAX_WORKER_CONNS ||
        hs.workerCount > (hs.chunkCount == 0 ? 1 : hs.chunkCount)) {
        p2p_log::logf("recv", "[recv] invalid transfer dimensions\n");
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }
    const uint32_t workerConns = hs.workerCount;

    std::string rawFileName(hs.nameLen, '\0');
    if (!recvAll(first, &rawFileName[0], (int)hs.nameLen)) {
        p2p_log::logf("recv", "[recv] recv fileName failed\n");
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }

    // === 请求用户确认 ===
    if (onConfirm) {
        const bool accepted = onConfirm(firstClientIp, rawFileName, hs.fileSize);
        const uint8_t response = accepted ? STATUS_OK : STATUS_REJECT;
        if (!sendAll(first, reinterpret_cast<const char*>(&response), 1)) {
            p2p_log::logf("recv", "[recv] failed to send confirm response\n");
            closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
        }
        if (!accepted) {
            p2p_log::logf("recv", "[recv] user rejected incoming transfer from %s\n",
                          firstClientIp.c_str());
            closesocket(first); closesocket(listenSock); WSACleanup(); return 4;
        }
    }

    std::string fileName = sanitizeFileName(rawFileName);
    std::string outPath = std::string(outDir) + "\\" + fileName;
    std::string partPath = outPath + ".p2p.part";
    std::string metaPath = outPath + ".p2p.resume";
    p2p_log::logf("recv", "[recv] fileSize=%llu chunkCount=%u chunkSize=%llu connections=%u name=%s\n",
           (unsigned long long)hs.fileSize, hs.chunkCount,
           (unsigned long long)hs.chunkSize, workerConns, fileName.c_str());
    p2p_log::logf("recv", "[recv] saving to %s\n", partPath.c_str());

    std::vector<uint8_t> bitmap;
    bool resumed = loadResumeState(metaPath, hs, fileName, bitmap);
    FILE* part = resumed ? openUtf8File(partPath, L"r+b") : nullptr;
    if (part) {
        _fseeki64(part, 0, SEEK_END);
        resumed = static_cast<uint64_t>(_ftelli64(part)) == hs.fileSize;
        fclose(part);
    } else {
        resumed = false;
    }
    if (!resumed) {
        bitmap.assign((static_cast<size_t>(hs.chunkCount) + 7) / 8, 0);
        // 先把文件设为目标长度：多连接乱序写入时避免反复扩展文件。
        std::wstring widePartPath;
        HANDLE newPart = utf8ToWide(partPath, widePartPath)
            ? CreateFileW(widePartPath.c_str(), GENERIC_WRITE, 0, nullptr,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)
            : INVALID_HANDLE_VALUE;
        bool fileReady = newPart != INVALID_HANDLE_VALUE;
        if (fileReady) {
            LARGE_INTEGER targetSize{};
            targetSize.QuadPart = static_cast<LONGLONG>(hs.fileSize);
            fileReady = SetFilePointerEx(newPart, targetSize, nullptr, FILE_BEGIN) &&
                        SetEndOfFile(newPart);
            CloseHandle(newPart);
        }
        if (!fileReady) {
            p2p_log::logf("recv", "[recv] fopen failed: %s\n", partPath.c_str());
            closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
        }
        if (!saveResumeState(metaPath, hs, fileName, bitmap)) {
            p2p_log::logf("recv", "[recv] failed to initialize resumable file\n");
            closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
        }
    }
    uint64_t receivedAtStart = countReceivedBytes(hs, bitmap);
    p2p_log::logf("recv", "[recv] resume: %llu/%llu bytes already present\n",
                  static_cast<unsigned long long>(receivedAtStart),
                  static_cast<unsigned long long>(hs.fileSize));
    p2p_log::progressf("[recv]", receivedAtStart, hs.fileSize);
    std::vector<uint64_t> workerTotals(workerConns, 0);
    for (uint32_t i = 0; i < hs.chunkCount; ++i) {
        if (!bitmapContains(bitmap, i))
            workerTotals[i % workerConns] += expectedBlockLength(hs, i);
    }
    ReceiveProgressReporter progress(receivedAtStart, hs.fileSize,
                                     std::move(workerTotals), onProgress);
    progress.report(true);

    uint32_t bitmapLen = htonl(static_cast<uint32_t>(bitmap.size()));
    if (!sendAll(first, reinterpret_cast<const char*>(&bitmapLen), sizeof(bitmapLen)) ||
        (!bitmap.empty() && !sendAll(first, reinterpret_cast<const char*>(bitmap.data()),
                                     static_cast<int>(bitmap.size())))) {
        p2p_log::logf("recv", "[recv] failed to send resume map\n");
        closesocket(first); closesocket(listenSock); WSACleanup(); return 1;
    }

    std::vector<SOCKET> workers;
    workers.push_back(first);
    p2p_log::logf("recv", "[recv] accepting %u sender-selected connections\n", workerConns);
    for (uint32_t i = 1; i < workerConns; i++) {
        SOCKET w = acceptWhileRunning(listenSock, running);
        if (w == INVALID_SOCKET) {
            if (running && !running->load()) {
                for (SOCKET accepted : workers) closesocket(accepted);
                closesocket(listenSock); WSACleanup(); return 3;
            }
            p2p_log::logf("recv", "[recv] accept worker %d failed: %d\n",
                          i, WSAGetLastError());
            for (SOCKET accepted : workers) closesocket(accepted);
            closesocket(listenSock); WSACleanup(); return 1;
        }
        tuneRecvSocket(w);
        workers.push_back(w);
    }
    p2p_log::logf("recv", "[recv] %u worker conns accepted\n", workerConns);

    std::atomic<uint64_t> receivedBytes{receivedAtStart};
    std::atomic<bool> failed{false};
    std::mutex bitmapMutex;
    std::mutex progressMutex;
    std::chrono::steady_clock::time_point lastProgressUpdate =
        std::chrono::steady_clock::now();

    std::vector<std::thread> threads;
    threads.reserve(workerConns);
    for (uint32_t i = 0; i < workerConns; i++) {
        RecvWorkerCtx ctx{workers[i], i, hs, partPath, metaPath, fileName,
                          &bitmap, &bitmapMutex, &progressMutex, &lastProgressUpdate,
                          &receivedBytes, &progress, &failed};
        threads.emplace_back(recvWorkerThread, ctx);
    }
    for (auto& t : threads) t.join();
    progress.report(true);

    bool allBlocksReceived = true;
    for (uint32_t i = 0; i < hs.chunkCount; ++i) {
        if (!bitmapContains(bitmap, i)) { allBlocksReceived = false; break; }
    }
    bool ok = !failed.load() && allBlocksReceived && receivedBytes.load() == hs.fileSize;
    std::string finalPath;
    if (ok) {
        // 精确裁剪到 fileSize，兼容乱序写入/最后一块长度不足
        std::wstring widePartPath;
        HANDLE hFile = utf8ToWide(partPath, widePartPath)
            ? CreateFileW(widePartPath.c_str(), GENERIC_WRITE, 0, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
            : INVALID_HANDLE_VALUE;
        if (hFile != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER newSize;
            newSize.QuadPart = static_cast<LONGLONG>(hs.fileSize);
            if (SetFilePointerEx(hFile, newSize, nullptr, FILE_BEGIN))
                SetEndOfFile(hFile);
            CloseHandle(hFile);
        }
        if (!finalizeReceivedFile(partPath, outPath, finalPath)) {
            p2p_log::logf("recv", "[recv] failed to finalize file: %lu\n", GetLastError());
            ok = false;
        } else if (finalPath != outPath) {
            p2p_log::logf("recv", "[recv] destination is in use; saved as %s\n",
                          finalPath.c_str());
        }
    }
    if (ok) removeUtf8File(metaPath);
    const uint8_t finalStatus = ok ? STATUS_DONE : STATUS_IO_FAIL;
    if (!sendAll(workers[0], reinterpret_cast<const char*>(&finalStatus), 1))
        p2p_log::logf("recv", "[recv] failed to send final transfer status\n");
    const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - transferStart).count();
    if (elapsedNsOut)
        *elapsedNsOut = static_cast<uint64_t>(elapsedNs);
    p2p_log::logf("recv", "[recv] elapsed_ns=%llu transferred_bytes=%llu\n",
                  static_cast<unsigned long long>(elapsedNs),
                  static_cast<unsigned long long>(
                      receivedBytes.load() - receivedAtStart));
    p2p_log::logf("recv", "[recv] received=%llu/%llu -> %s\n",
           (unsigned long long)receivedBytes.load(), (unsigned long long)hs.fileSize,
           ok ? "SUCCESS" : "FAILED");

    for (SOCKET w : workers) closesocket(w);
    closesocket(listenSock);
    WSACleanup();
    return ok ? 0 : 2;
}

} // namespace recv_ns
