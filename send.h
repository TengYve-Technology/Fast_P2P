#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <queue>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <memory>
#include <io.h>
#include <windows.h>
#include "proto.h"
#include "p2p_log.h"

namespace send_ns {

static const int ERR_REJECTED = -100;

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

static void tuneSendSocket(SOCKET s) {
    int buf = TRANSFER_BUFFER_SIZE;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char*)&buf, sizeof(buf));
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nodelay, sizeof(nodelay));
}

static std::string baseName(const std::string& p) {
    size_t pos = p.find_last_of("\\/");
    return pos == std::string::npos ? p : p.substr(pos + 1);
}

static bool fingerprintFile(FILE* fp, uint64_t fileSize, uint64_t& fingerprint) {
    const intptr_t rawHandle = _get_osfhandle(_fileno(fp));
    if (rawHandle == -1) return false;
    FILETIME writeTime{};
    if (!GetFileTime(reinterpret_cast<HANDLE>(rawHandle), nullptr, nullptr, &writeTime))
        return false;
    BY_HANDLE_FILE_INFORMATION fileInfo{};
    if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(rawHandle), &fileInfo))
        return false;

    uint64_t hash = 14695981039346656037ULL;
    auto updateHash = [&hash](const uint8_t* data, size_t length) {
        for (size_t i = 0; i < length; ++i) {
            hash ^= data[i];
            hash *= 1099511628211ULL;
        }
    };
    updateHash(reinterpret_cast<const uint8_t*>(&fileSize), sizeof(fileSize));
    updateHash(reinterpret_cast<const uint8_t*>(&writeTime), sizeof(writeTime));
    updateHash(reinterpret_cast<const uint8_t*>(&fileInfo.dwVolumeSerialNumber),
               sizeof(fileInfo.dwVolumeSerialNumber));
    updateHash(reinterpret_cast<const uint8_t*>(&fileInfo.nFileIndexHigh),
               sizeof(fileInfo.nFileIndexHigh));
    updateHash(reinterpret_cast<const uint8_t*>(&fileInfo.nFileIndexLow),
               sizeof(fileInfo.nFileIndexLow));

    uint8_t buffer[64 * 1024];
    const uint64_t sampleSize = (std::min)(fileSize, static_cast<uint64_t>(sizeof(buffer)));
    const uint64_t offsets[] = {
        0,
        fileSize > sampleSize ? (fileSize - sampleSize) / 2 : 0,
        fileSize > sampleSize ? fileSize - sampleSize : 0
    };
    uint64_t previousOffset = UINT64_MAX;
    for (uint64_t offset : offsets) {
        if (offset == previousOffset) continue;
        previousOffset = offset;
        if (_fseeki64(fp, static_cast<long long>(offset), SEEK_SET) != 0) return false;
        size_t read = fread(buffer, 1, static_cast<size_t>(sampleSize), fp);
        if (read != sampleSize) return false;
        updateHash(buffer, read);
    }
    if (_fseeki64(fp, 0, SEEK_SET) != 0) return false;
    fingerprint = hash;
    return true;
}

struct BlockTask { uint32_t index; uint64_t len; };

struct BoundedQueue {
    std::mutex mtx;
    std::condition_variable notEmpty;
    std::condition_variable notFull;
    std::queue<BlockTask> q;
    size_t cap;
    bool closed = false;
    explicit BoundedQueue(size_t c) : cap(c) {}

    bool push(BlockTask&& t) {
        std::unique_lock<std::mutex> lk(mtx);
        notFull.wait(lk, [&] { return q.size() < cap || closed; });
        if (closed) return false;
        q.push(std::move(t));
        notEmpty.notify_one();
        return true;
    }
    bool pop(BlockTask& out) {
        std::unique_lock<std::mutex> lk(mtx);
        notEmpty.wait(lk, [&] { return !q.empty() || closed; });
        if (q.empty()) return false;
        out = std::move(q.front());
        q.pop();
        notFull.notify_one();
        return true;
    }
    bool tryPop(BlockTask& out, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mtx);
        if (!notEmpty.wait_for(lk, timeout, [&] { return !q.empty() || closed; }))
            return false;
        if (q.empty()) return false;
        out = std::move(q.front());
        q.pop();
        notFull.notify_one();
        return true;
    }
    bool isClosed() {
        std::lock_guard<std::mutex> lk(mtx);
        return closed;
    }
    void close() {
        std::lock_guard<std::mutex> lk(mtx);
        closed = true;
        notEmpty.notify_all();
        notFull.notify_all();
    }
};

struct ProgressReporter;

struct SenderCtx {
    SOCKET s;
    BoundedQueue* queue;
    std::atomic<bool>* failed;
    ProgressReporter* progress;
    const std::string* path;
    uint64_t chunkSize;
    uint32_t workerIndex;
};

struct ProgressReporter {
    uint64_t initialBytes;
    uint64_t total;
    std::vector<uint64_t> workerTotals;
    std::vector<uint64_t> workerCompleted;
    std::vector<uint64_t> workerInFlight;
    std::function<void(uint64_t, uint64_t,
                       const std::vector<uint64_t>&,
                       const std::vector<uint64_t>&)> callback;
    std::mutex mutex;
    std::chrono::steady_clock::time_point lastConsoleUpdate{};
    std::chrono::steady_clock::time_point lastCallbackUpdate{};

    ProgressReporter(uint64_t initial, uint64_t size,
                     std::vector<uint64_t> perWorkerTotals,
                     std::function<void(uint64_t, uint64_t,
                                        const std::vector<uint64_t>&,
                                        const std::vector<uint64_t>&)> onProgress)
        : initialBytes(initial), total(size), workerTotals(std::move(perWorkerTotals)),
          workerCompleted(workerTotals.size(), 0),
          workerInFlight(workerTotals.size(), 0), callback(std::move(onProgress)) {}

    uint64_t currentBytesLocked() const {
        uint64_t current = initialBytes;
        for (size_t i = 0; i < workerCompleted.size(); ++i)
            current += workerCompleted[i] + workerInFlight[i];
        return (std::min)(current, total);
    }

    void reportLocked(bool force) {
        const auto now = std::chrono::steady_clock::now();
        const uint64_t current = currentBytesLocked();
        const bool complete = current >= total;
        const bool showConsole = force ||
            lastConsoleUpdate.time_since_epoch().count() == 0 ||
            now - lastConsoleUpdate >= std::chrono::milliseconds(500) || complete;
        const bool notifyUi = callback && (force ||
            lastCallbackUpdate.time_since_epoch().count() == 0 ||
            now - lastCallbackUpdate >= std::chrono::milliseconds(250) || complete);
        if (showConsole) {
            lastConsoleUpdate = now;
            p2p_log::progressf("[send]", current, total);
        }
        if (notifyUi) {
            lastCallbackUpdate = now;
            std::vector<uint64_t> threadBytes(workerCompleted.size());
            for (size_t i = 0; i < threadBytes.size(); ++i)
                threadBytes[i] = workerCompleted[i] + workerInFlight[i];
            callback(current, total, threadBytes, workerTotals);
        }
    }

    void report(bool force = false) {
        std::lock_guard<std::mutex> lock(mutex);
        reportLocked(force);
    }

    void setInFlight(uint32_t workerIndex, uint64_t bytes) {
        static constexpr uint64_t GRANULARITY = 256 * 1024;
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t prev = workerInFlight[workerIndex];
        if (bytes == 0 || bytes < prev || bytes - prev >= GRANULARITY) {
            workerInFlight[workerIndex] = bytes;
            reportLocked(false);
        }
    }

    void complete(uint32_t workerIndex, uint64_t bytes, uint64_t remainingInFlight) {
        std::lock_guard<std::mutex> lock(mutex);
        workerCompleted[workerIndex] += bytes;
        workerInFlight[workerIndex] = remainingInFlight;
        reportLocked(false);
    }

    void clearInFlight(uint32_t workerIndex, uint64_t remainingInFlight = 0) {
        std::lock_guard<std::mutex> lock(mutex);
        workerInFlight[workerIndex] = remainingInFlight;
        reportLocked(false);
    }

    uint64_t currentBytes() {
        std::lock_guard<std::mutex> lock(mutex);
        return currentBytesLocked();
    }
};

// ===== 核心改动：动态超时 + 单回执等待 =====
static void senderWorkerThread(SenderCtx ctx) {
    FILE* fp = openUtf8File(*ctx.path, L"rb");
    if (!fp) {
        p2p_log::logf("send", "[send] worker failed to reopen source file\n");
        ctx.failed->store(true);
        shutdown(ctx.s, SD_SEND);
        return;
    }
    std::vector<uint8_t> buffer(TRANSFER_BUFFER_SIZE);

    struct InFlight { uint32_t index; uint64_t len; };
    std::vector<InFlight> inflight;
    inflight.reserve(MAX_INFLIGHT_PER_WORKER);
    std::deque<BlockTask> retries;
    uint64_t pendingBytes = 0;

    // ===== 速度跟踪：EMA 块完成时间 =====
    std::chrono::steady_clock::time_point lastAckTime = std::chrono::steady_clock::now();
    double emaBlockMs = 1000.0;   // 初始 1 秒

    auto computeTimeoutMs = [&]() -> DWORD {
        // 超时 = EMA 块完成时间 × 10，下限 30s，上限 120s
        DWORD base = static_cast<DWORD>(emaBlockMs * 10.0);
        if (base < 30000) base = 30000;
        if (base > 120000) base = 120000;
        return base;
    };

    auto updateSpeed = [&]() {
        auto now = std::chrono::steady_clock::now();
        auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastAckTime);
        double ms = static_cast<double>(delta.count());
        if (ms < 10.0) ms = 10.0;
        emaBlockMs = emaBlockMs * 0.7 + ms * 0.3;
        lastAckTime = now;
    };

    // 返回值：0=收到回执；1=超时；2=其他错误
    auto waitOneAck = [&](uint8_t& outStatus) -> int {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(ctx.s, &readSet);
        DWORD timeoutMs = computeTimeoutMs();
        timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready == SOCKET_ERROR) return 2;
        if (ready == 0) return 1;    // 超时
        int n = recv(ctx.s, (char*)&outStatus, 1, 0);
        return n == 1 ? 0 : 2;
    };

    auto sendBlock = [&](const BlockTask& task) -> bool {
        BlockHeader hdr{task.index, task.len};
        const uint64_t offset = static_cast<uint64_t>(task.index) * ctx.chunkSize;
        if (_fseeki64(fp, static_cast<long long>(offset), SEEK_SET) != 0 ||
            !sendAll(ctx.s, reinterpret_cast<const char*>(&hdr), sizeof(hdr)))
            return false;
        uint64_t remaining = task.len;
            uint32_t crcState = 0xFFFFFFFFu;
        while (remaining > 0) {
            const size_t amount = static_cast<size_t>(
                remaining < buffer.size() ? remaining : buffer.size());
            if (fread(buffer.data(), 1, amount, fp) != amount) return false;
            crcState = crc32_update(crcState, buffer.data(), amount);
            if (!sendAll(ctx.s, reinterpret_cast<const char*>(buffer.data()),
                         static_cast<int>(amount)))
                return false;
            remaining -= amount;
            pendingBytes += amount;
            ctx.progress->setInFlight(ctx.workerIndex, pendingBytes);
        }
        const uint32_t blockCrc = crcState ^ 0xFFFFFFFFu;
        if (!sendAll(ctx.s, reinterpret_cast<const char*>(&blockCrc), sizeof(blockCrc)))
            return false;
        return true;
    };

    auto handleAck = [&](uint8_t st, const InFlight& f) -> bool {
        pendingBytes -= f.len;
        if (st == STATUS_OK) {
            ctx.progress->complete(ctx.workerIndex, f.len, pendingBytes);
            return true;
        }
        if (st == STATUS_CRC_FAIL) {
            ctx.progress->clearInFlight(ctx.workerIndex, pendingBytes);
            retries.push_back({f.index, f.len});
            return true;
        }
        return false;
    };

    BlockTask task;
    bool queueDone = false;

    while (!ctx.failed->load()) {
        // 1) 窗口未满且队列没关闭：尝试取块并发出去
        if (!retries.empty() || (!queueDone && (int)inflight.size() < MAX_INFLIGHT_PER_WORKER)) {
            bool gotTask = false;
            if (!retries.empty()) {
                task = retries.front();
                retries.pop_front();
                gotTask = true;
            } else if (inflight.empty()) {
                // inflight 为空，说明没回执可等，直接阻塞等队列
                gotTask = ctx.queue->pop(task);
                if (!gotTask) queueDone = true;
            } else {
                // inflight 非空，非阻塞取块，优先处理回执
                gotTask = ctx.queue->tryPop(task, std::chrono::milliseconds(0));
                if (!gotTask && ctx.queue->isClosed()) queueDone = true;
            }
            if (gotTask) {
                if (!sendBlock(task)) {
                    ctx.failed->store(true);
                    break;
                }
                inflight.push_back({task.index, task.len});
                continue;
            }
        }

        // 2) 队列完成且 inflight 空 → 全部完成
        if (queueDone && inflight.empty()) break;

        // 3) inflight 空但队列没关（producer 卡了），稍等再试
        if (inflight.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        // 4) 等一个回执腾窗口（动态超时）
        uint8_t st = 0;
        int rc = waitOneAck(st);
        if (rc == 1) {
            p2p_log::logf("send", "[send] worker %u timeout waiting ack "
                          "(inflight=%zu, ema=%.0fms, timeout=%lums)\n",
                          ctx.workerIndex, inflight.size(), emaBlockMs,
                          static_cast<unsigned long>(computeTimeoutMs()));
            ctx.failed->store(true);
            break;
        }
        if (rc != 0) {
            ctx.failed->store(true);
            break;
        }
        updateSpeed();
        InFlight f = inflight.front();
        inflight.erase(inflight.begin());
        if (!handleAck(st, f)) {
            ctx.failed->store(true);
            break;
        }
    }

    fclose(fp);
    shutdown(ctx.s, SD_SEND);
}

static void producerThread(uint64_t fileSize, uint64_t chunkSize,
                           uint32_t chunkCount, const std::vector<uint8_t>* resumeBitmap,
                           std::vector<std::unique_ptr<BoundedQueue>>* queues,
                           std::atomic<bool>* failed) {
    for (uint32_t i = 0; i < chunkCount && !failed->load(); i++) {
        if (((*resumeBitmap)[i / 8] & static_cast<uint8_t>(1u << (i % 8))) != 0)
            continue;
        uint64_t offset = (uint64_t)i * chunkSize;
        uint64_t remain = fileSize - offset;
        uint64_t len = remain < chunkSize ? remain : chunkSize;
        BlockTask task{i, len};
        const size_t workerIndex = i % queues->size();
        if (!(*queues)[workerIndex]->push(std::move(task))) break;
    }
    for (const auto& queue : *queues) queue->close();
}

inline int send_run(const char* ip, int port, const char* path, int workerConns,
                    std::function<void(uint64_t, uint64_t,
                                       const std::vector<uint64_t>&,
                                       const std::vector<uint64_t>&)> onProgress = {},
                    std::function<void(int)> onConnectError = {},
                    uint64_t* elapsedNsOut = nullptr) {
    if (elapsedNsOut) *elapsedNsOut = 0;
    if (workerConns < 1 || workerConns > static_cast<int>(MAX_WORKER_CONNS)) {
        p2p_log::logf("send", "[send] connection count must be between 1 and %u\n",
                      MAX_WORKER_CONNS);
        return 1;
    }

    const auto preparationStart = std::chrono::steady_clock::now();
    FILE* fp = openUtf8File(path, L"rb");
    if (!fp) { p2p_log::logf("send", "[send] fopen failed\n"); return 1; }
    _fseeki64(fp, 0, SEEK_END);
    uint64_t fileSize = (uint64_t)_ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);

    uint32_t chunkCount = fileSize == 0
        ? 0
        : static_cast<uint32_t>((std::min)(
              static_cast<uint64_t>(MAX_CHUNK_COUNT),
              fileSize / TARGET_CHUNK_SIZE +
                  (fileSize % TARGET_CHUNK_SIZE != 0 ? 1ULL : 0ULL)));
    uint64_t chunkSize = chunkCount == 0
        ? 1
        : fileSize / chunkCount + (fileSize % chunkCount != 0 ? 1ULL : 0ULL);
    const uint32_t connectionCount = static_cast<uint32_t>(
        (std::min)(static_cast<uint64_t>(workerConns),
                   static_cast<uint64_t>(chunkCount == 0 ? 1 : chunkCount)));
    uint64_t fileFingerprint = 0;
    if (!fingerprintFile(fp, fileSize, fileFingerprint)) {
        p2p_log::logf("send", "[send] failed to fingerprint input file\n");
        fclose(fp);
        return 1;
    }
    std::string fileName = baseName(path);
    if (fileName.size() > 4096) fileName.resize(4096);
    p2p_log::logf("send", "[send] fileSize=%llu chunkSize=%llu chunkCount=%u connections=%u name=%s\n",
           (unsigned long long)fileSize, (unsigned long long)chunkSize, chunkCount,
           connectionCount, fileName.c_str());

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        p2p_log::logf("send", "[send] WSAStartup failed\n"); fclose(fp); return 1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = inet_addr(ip);
    if (addr.sin_addr.s_addr == INADDR_NONE) {
        p2p_log::logf("send", "[send] invalid ip\n");
        WSACleanup(); fclose(fp); return 1;
    }

    std::vector<SOCKET> workers;
    SOCKET ctrl = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ctrl == INVALID_SOCKET) {
        p2p_log::logf("send", "[send] socket failed\n");
        WSACleanup(); fclose(fp); return 1;
    }
    if (connect(ctrl, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        p2p_log::logf("send", "[send] connect control to %s:%d failed: %d\n", ip, port, error);
        if (error == WSAECONNREFUSED) {
            p2p_log::logf("send", "[send] target is not accepting connections; start receiving on the target and check its IP, port, and firewall\n");
            if (onConnectError) onConnectError(error);
        }
        closesocket(ctrl);
        WSACleanup(); fclose(fp); return 1;
    }
    tuneSendSocket(ctrl);
    workers.push_back(ctrl);
    Handshake hs{fileSize, fileFingerprint, chunkSize, chunkCount, connectionCount,
                 static_cast<uint32_t>(fileName.size())};
    if (!sendAll(ctrl, (char*)&hs, sizeof(hs)) ||
        !sendAll(ctrl, fileName.data(), (int)fileName.size())) {
        p2p_log::logf("send", "[send] send handshake failed\n");
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }

    // 等待接收端确认
    uint8_t confirmStatus = 0;
    if (!recvAll(ctrl, reinterpret_cast<char*>(&confirmStatus), 1)) {
        p2p_log::logf("send", "[send] receiver disconnected before confirming\n");
        if (onConnectError) onConnectError(WSAECONNABORTED);
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }
    if (confirmStatus == STATUS_REJECT) {
        p2p_log::logf("send", "[send] receiver rejected the transfer\n");
        if (onConnectError) onConnectError(ERR_REJECTED);
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }
    if (confirmStatus != STATUS_OK) {
        p2p_log::logf("send", "[send] unexpected confirm status %u\n", confirmStatus);
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }

    uint32_t networkBitmapLen = 0;
    if (!recvAll(ctrl, reinterpret_cast<char*>(&networkBitmapLen), sizeof(networkBitmapLen))) {
        p2p_log::logf("send", "[send] failed to receive resume map length\n");
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }
    uint32_t bitmapLen = ntohl(networkBitmapLen);
    uint32_t expectedBitmapLen = (chunkCount + 7u) / 8u;
    if (bitmapLen != expectedBitmapLen) {
        p2p_log::logf("send", "[send] invalid resume map length %u\n", bitmapLen);
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }
    std::vector<uint8_t> resumeBitmap(bitmapLen, 0);
    if (!resumeBitmap.empty() &&
        !recvAll(ctrl, reinterpret_cast<char*>(resumeBitmap.data()),
                 static_cast<int>(resumeBitmap.size()))) {
        p2p_log::logf("send", "[send] failed to receive resume map\n");
        for (SOCKET c : workers) closesocket(c);
        WSACleanup(); fclose(fp); return 1;
    }
    // 接收端确认后再建立数据连接，避免空闲连接在等待确认期间失效。
    for (uint32_t i = 1; i < connectionCount; ++i) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET ||
            connect(s, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
            const int error = s == INVALID_SOCKET ? WSAGetLastError() : WSAGetLastError();
            p2p_log::logf("send", "[send] connect worker %u to %s:%d failed: %d\n",
                          i, ip, port, error);
            if (s != INVALID_SOCKET) closesocket(s);
            if (onConnectError) onConnectError(error);
            for (SOCKET c : workers) closesocket(c);
            WSACleanup(); fclose(fp); return 1;
        }
        tuneSendSocket(s);
        workers.push_back(s);
    }

    uint64_t resumedBytes = 0;
    for (uint32_t i = 0; i < chunkCount; ++i) {
        if ((resumeBitmap[i / 8] & static_cast<uint8_t>(1u << (i % 8))) != 0) {
            const uint64_t offset = static_cast<uint64_t>(i) * chunkSize;
            const uint64_t remain = fileSize - offset;
            resumedBytes += remain < chunkSize ? remain : chunkSize;
        }
    }
    std::vector<uint64_t> workerTotals(connectionCount, 0);
    for (uint32_t i = 0; i < chunkCount; ++i) {
        if ((resumeBitmap[i / 8] & static_cast<uint8_t>(1u << (i % 8))) == 0) {
            const uint64_t offset = static_cast<uint64_t>(i) * chunkSize;
            const uint64_t remain = fileSize - offset;
            workerTotals[i % connectionCount] += remain < chunkSize ? remain : chunkSize;
        }
    }
    const auto preparationNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - preparationStart).count();
    p2p_log::logf("send", "[send] prepare_elapsed_ns=%llu\n",
                  static_cast<unsigned long long>(preparationNs));
    const auto transferStart = std::chrono::steady_clock::now();
    ProgressReporter progress(resumedBytes, fileSize, std::move(workerTotals),
                              std::move(onProgress));
    progress.report(true);

    std::vector<std::unique_ptr<BoundedQueue>> queues;
    queues.reserve(connectionCount);
    for (uint32_t i = 0; i < connectionCount; ++i)
        queues.emplace_back(new BoundedQueue(WORKER_QUEUE_DEPTH));
    std::atomic<bool> failed{false};
    std::thread producer(producerThread, fileSize, chunkSize, chunkCount,
                         &resumeBitmap, &queues, &failed);
    const std::string sourcePath(path);
    std::vector<std::thread> threads;
    threads.reserve(connectionCount);
    for (uint32_t i = 0; i < connectionCount; i++) {
        SenderCtx ctx{workers[i], queues[i].get(), &failed, &progress,
                      &sourcePath, chunkSize, i};
        threads.emplace_back(senderWorkerThread, ctx);
    }
    producer.join();
    for (auto& t : threads) t.join();

    progress.report(true);
    if (!failed.load()) {
        uint8_t finalStatus = 0;
        if (!recvAll(ctrl, reinterpret_cast<char*>(&finalStatus), 1)) {
            p2p_log::logf("send", "[send] receiver did not confirm file finalization\n");
            failed.store(true);
        } else if (finalStatus != STATUS_DONE) {
            p2p_log::logf("send", "[send] receiver failed to finalize the file\n");
            failed.store(true);
        } else {
            p2p_log::logf("send", "[send] receiver confirmed file saved\n");
        }
    } else {
        p2p_log::logf("send", "[send] failed\n");
    }
    const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - transferStart).count();
    if (elapsedNsOut)
        *elapsedNsOut = static_cast<uint64_t>(elapsedNs);
    p2p_log::logf("send", "[send] elapsed_ns=%llu transferred_bytes=%llu\n",
                  static_cast<unsigned long long>(elapsedNs),
                  static_cast<unsigned long long>(
                      progress.currentBytes() - resumedBytes));

    fclose(fp);
    for (SOCKET s : workers) closesocket(s);
    WSACleanup();
    return failed.load() ? 2 : 0;
}

} // namespace send_ns
