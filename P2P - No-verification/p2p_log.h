#pragma once
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace p2p_log {

inline std::mutex outputMutex;

inline void logf(const char* role, const char* format, ...) {
    va_list args;
    va_start(args, format);
    va_list measureArgs;
    va_copy(measureArgs, args);
    int length = std::vsnprintf(nullptr, 0, format, measureArgs);
    va_end(measureArgs);
    if (length < 0) {
        va_end(args);
        std::fputs("[p2p] failed to format log line\n", stderr);
        return;
    }

    std::vector<char> buffer(static_cast<size_t>(length) + 1);
    int written = std::vsnprintf(buffer.data(), buffer.size(), format, args);
    va_end(args);
    if (written < 0) {
        std::fputs("[p2p] failed to format log line\n", stderr);
        return;
    }

    std::lock_guard<std::mutex> lock(outputMutex);
    (void)role;
    std::fwrite(buffer.data(), 1, static_cast<size_t>(written), stdout);
    std::fflush(stdout);
}

inline void progressf(const char* role, uint64_t current, uint64_t total) {
    const uint64_t bounded = total ? (std::min)(current, total) : 0;
    const unsigned percent = total
        ? static_cast<unsigned>((static_cast<long double>(bounded) * 100.0L) / total)
        : 100;
    const unsigned filled = percent * 24 / 100;

    std::lock_guard<std::mutex> lock(outputMutex);
    std::fprintf(stdout, "%s [", role);
    for (unsigned i = 0; i < 24; ++i)
        std::fputc(i < filled ? '#' : '-', stdout);
    std::fprintf(stdout, "] %3u%% (%llu/%llu bytes)\n",
                 percent,
                 static_cast<unsigned long long>(bounded),
                 static_cast<unsigned long long>(total));
    std::fflush(stdout);
}

} // namespace p2p_log
