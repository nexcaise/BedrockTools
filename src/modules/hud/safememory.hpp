#pragma once

// Small helpers used by the Debug Menu to inspect game memory defensively.
// Only used for one-time runtime calibration; hot paths read memory directly.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace bedrocktools::sdk::mem {

// Fault-tolerant read: write() to a pipe fails with EFAULT instead of crashing
// when the source range is not mapped.
class SafeReader {
public:
    SafeReader() {
        if (pipe(mFds) == 0) {
            mOk = true;
            fcntl(mFds[0], F_SETFL, O_NONBLOCK);
            fcntl(mFds[1], F_SETFL, O_NONBLOCK);
        }
    }
    ~SafeReader() {
        if (mOk) { close(mFds[0]); close(mFds[1]); }
    }
    SafeReader(const SafeReader&) = delete;
    SafeReader& operator=(const SafeReader&) = delete;

    bool read(const void* address, void* out, std::size_t size) {
        if (!mOk || !address || !out || size == 0 || size > kMaxRead) return false;
        const auto written = ::write(mFds[1], address, size);
        if (written != static_cast<ssize_t>(size)) {
            drain();
            return false;
        }
        std::size_t got = 0;
        auto* dst = static_cast<std::uint8_t*>(out);
        while (got < size) {
            const auto n = ::read(mFds[0], dst + got, size - got);
            if (n <= 0) { drain(); return false; }
            got += static_cast<std::size_t>(n);
        }
        return true;
    }

    template <class T>
    bool readValue(const void* address, T& out) { return read(address, &out, sizeof(T)); }

private:
    static constexpr std::size_t kMaxRead = 4096;

    void drain() {
        std::uint8_t sink[256];
        while (::read(mFds[0], sink, sizeof(sink)) > 0) {}
    }

    int  mFds[2] = {-1, -1};
    bool mOk = false;
};

// One reader per thread (each owns a pipe).
inline SafeReader& reader() {
    static thread_local SafeReader instance;
    return instance;
}

inline std::uint64_t u64(const std::uint8_t* base, std::size_t off = 0) {
    std::uint64_t v;
    std::memcpy(&v, base + off, sizeof(v));
    return v;
}

inline bool isPtr(std::uint64_t v) {
    return v >= 0x10000ull && v < (1ull << 48) && (v & 7u) == 0;
}

// Parses a libc++ (Android) std::string stored at `b` (needs 24 readable bytes).
inline bool parseLibcxxString(const std::uint8_t* b, std::string& out, std::size_t maxLen = 96) {
    const std::uint8_t first = b[0];
    if ((first & 1u) == 0) {                      // short string, inline
        const std::size_t len = first >> 1;
        if (len == 0 || len > 22 || b[1 + len] != 0) return false;
        out.assign(reinterpret_cast<const char*>(b) + 1, len);
        return true;
    }
    const std::uint64_t cap = u64(b) & ~1ull, size = u64(b, 8), ptr = u64(b, 16);
    if (size < 23 || size > maxLen || cap < size || cap > (1u << 20) || !isPtr(ptr)) return false;
    char tmp[160];
    if (!reader().read(reinterpret_cast<const void*>(ptr), tmp, size + 1) || tmp[size] != 0) return false;
    out.assign(tmp, size);
    return true;
}

// "namespace:name" made of [a-z0-9_.-/]
inline bool looksLikeIdentifier(const std::string& s) {
    const auto colon = s.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) return false;
    if (s.find(':', colon + 1) != std::string::npos) return false;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.' || c == '-' || c == '/' || c == ':';
        if (!ok) return false;
    }
    return true;
}

}  // namespace bedrocktools::sdk::mem
