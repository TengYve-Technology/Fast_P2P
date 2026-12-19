#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <mutex>
#include "p2p_log.h"

namespace discovery_ns {

static const u_short DISCOVERY_PORT = 9002;
static const size_t MAX_NAME_BYTES = 128;
static const ULONGLONG DEVICE_TIMEOUT_MS = 5000;

#pragma pack(push, 1)
struct BeaconHeader {
    char magic[8];
    uint16_t tcpPort;
    uint16_t nameLen;
    uint8_t instanceId[16];
};
#pragma pack(pop)

struct Device {
    std::string name;
    std::string ip;
    int port;
    std::string id;
    ULONGLONG lastSeen;
};

static std::mutex g_nameMutex;
static std::string g_displayName = "P2P 设备";
static std::atomic<int> g_tcpPort{9001};
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_advertising{false};
static std::thread g_thread;
static std::mutex g_devicesMutex;
static std::vector<Device> g_devices;
static uint8_t g_instanceId[16]{};

static bool isValidName(const std::string& name) {
    if (name.empty() || name.size() > MAX_NAME_BYTES) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                               static_cast<int>(name.size()), nullptr, 0) > 0;
}

inline bool set_name(const std::string& name) {
    if (!isValidName(name)) return false;
    std::lock_guard<std::mutex> lock(g_nameMutex);
    g_displayName = name;
    return true;
}

inline std::string get_name() {
    std::lock_guard<std::mutex> lock(g_nameMutex);
    return g_displayName;
}

inline void set_tcp_port(int port) {
    if (port > 0 && port <= 65535) g_tcpPort.store(port);
}

inline void set_listening(bool listening) {
    const bool previous = g_advertising.exchange(listening);
    if (previous != listening) {
        p2p_log::logf("discovery", "[discovery] UDP advertisement %s\n",
                      listening ? "enabled while listening" : "paused");
    }
}

inline std::vector<Device> get_devices() {
    std::lock_guard<std::mutex> lock(g_devicesMutex);
    ULONGLONG now = GetTickCount64();
    std::vector<Device> result;
    for (const auto& device : g_devices) {
        if (now - device.lastSeen <= DEVICE_TIMEOUT_MS) result.push_back(device);
    }
    return result;
}

static std::string idToString(const uint8_t* id) {
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(32);
    for (int i = 0; i < 16; ++i) {
        result.push_back(hex[id[i] >> 4]);
        result.push_back(hex[id[i] & 0x0f]);
    }
    return result;
}

static bool isOwnId(const uint8_t* id) {
    return std::memcmp(id, g_instanceId, sizeof(g_instanceId)) == 0;
}

static void recordDevice(const BeaconHeader& header, const char* nameBytes,
                         const sockaddr_in& source) {
    const uint16_t nameLen = ntohs(header.nameLen);
    const int port = ntohs(header.tcpPort);
    if (nameLen == 0 || nameLen > MAX_NAME_BYTES || port == 0 || isOwnId(header.instanceId))
        return;

    std::string name(nameBytes, nameLen);
    if (!isValidName(name)) return;
    const char* sourceIp = inet_ntoa(source.sin_addr);
    if (!sourceIp) return;

    Device device{name, sourceIp, port, idToString(header.instanceId), GetTickCount64()};
    std::lock_guard<std::mutex> lock(g_devicesMutex);
    for (auto& current : g_devices) {
        if (current.id == device.id) {
            current = std::move(device);
            return;
        }
    }
    g_devices.push_back(std::move(device));
}

static void run() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        p2p_log::logf("discovery", "[discovery] WSAStartup failed\n");
        g_running.store(false);
        return;
    }

    GUID id{};
    if (SUCCEEDED(CoCreateGuid(&id))) {
        std::memcpy(g_instanceId, &id, sizeof(g_instanceId));
    } else {
        uint64_t fallback[2] = {
            GetTickCount64(),
            (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                reinterpret_cast<uintptr_t>(&g_running)
        };
        std::memcpy(g_instanceId, fallback, sizeof(g_instanceId));
    }

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        p2p_log::logf("discovery", "[discovery] UDP socket failed: %d\n", WSAGetLastError());
        WSACleanup();
        g_running.store(false);
        return;
    }

    BOOL enabled = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    DWORD timeoutMs = 250;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(DISCOVERY_PORT);
    if (bind(sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
        p2p_log::logf("discovery", "[discovery] UDP bind %u failed: %d\n",
                      DISCOVERY_PORT, WSAGetLastError());
        closesocket(sock);
        WSACleanup();
        g_running.store(false);
        return;
    }

    sockaddr_in broadcast{};
    broadcast.sin_family = AF_INET;
    broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    broadcast.sin_port = htons(DISCOVERY_PORT);
    ULONGLONG nextBeacon = 0;
    char packet[sizeof(BeaconHeader) + MAX_NAME_BYTES];

    while (g_running.load()) {
        ULONGLONG now = GetTickCount64();
        if (g_advertising.load() && now >= nextBeacon) {
            std::string name = get_name();
            BeaconHeader header{{'P', '2', 'P', 'D', 'I', 'S', 'C', '1'},
                                htons(static_cast<uint16_t>(g_tcpPort.load())),
                                htons(static_cast<uint16_t>(name.size())), {}};
            std::memcpy(header.instanceId, g_instanceId, sizeof(g_instanceId));
            std::memcpy(packet, &header, sizeof(header));
            std::memcpy(packet + sizeof(header), name.data(), name.size());
            if (sendto(sock, packet, static_cast<int>(sizeof(header) + name.size()), 0,
                       reinterpret_cast<sockaddr*>(&broadcast), sizeof(broadcast)) == SOCKET_ERROR) {
                p2p_log::logf("discovery", "[discovery] UDP broadcast failed: %d\n", WSAGetLastError());
            }
            nextBeacon = now + 1000;
        } else if (!g_advertising.load()) {
            nextBeacon = 0;
        }

        sockaddr_in source{};
        int sourceLen = sizeof(source);
        int received = recvfrom(sock, packet, sizeof(packet), 0,
                                reinterpret_cast<sockaddr*>(&source), &sourceLen);
        if (received >= static_cast<int>(sizeof(BeaconHeader))) {
            BeaconHeader header{};
            std::memcpy(&header, packet, sizeof(header));
            if (std::memcmp(header.magic, "P2PDISC1", sizeof(header.magic)) == 0) {
                uint16_t nameLen = ntohs(header.nameLen);
                if (nameLen > 0 && nameLen <= MAX_NAME_BYTES &&
                    received == static_cast<int>(sizeof(header) + nameLen)) {
                    recordDevice(header, packet + sizeof(header), source);
                }
            }
        } else if (received == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error != WSAETIMEDOUT && error != WSAEWOULDBLOCK) {
                p2p_log::logf("discovery", "[discovery] UDP receive failed: %d\n", error);
                Sleep(100);
            }
        }

        now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lock(g_devicesMutex);
            g_devices.erase(std::remove_if(g_devices.begin(), g_devices.end(),
                [now](const Device& device) { return now - device.lastSeen > DEVICE_TIMEOUT_MS; }),
                g_devices.end());
        }
    }

    closesocket(sock);
    WSACleanup();
}

inline void start(int tcpPort) {
    set_tcp_port(tcpPort);
    if (g_running.exchange(true)) return;
    g_thread = std::thread(run);
}

inline void stop() {
    set_listening(false);
    g_running.store(false);
    if (g_thread.joinable()) g_thread.join();
}

} // namespace discovery_ns
