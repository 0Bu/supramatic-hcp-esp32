// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace supramatic::diagnostics {
struct LogEntry {
    uint64_t sequence{}, uptime_ms{};
    char     text[256]{};
};
struct LogWindow {
    uint64_t first{}, last{};
    uint32_t dropped{};
};

// Producers and readers never wait for a slow consumer. Locks cover one bounded copy only.
// Only reviewed project messages enter this ring; arbitrary SDK/third-party logs stay on USB.
class RamLog {
public:
    static constexpr size_t capacity = 32;
    void                    append(std::string_view line, uint64_t uptime_ms) noexcept {
        if (lock_.test_and_set(std::memory_order_acquire)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto& entry     = entries_[next_ % capacity];
        entry.sequence  = ++next_;
        entry.uptime_ms = uptime_ms;
        // Reject whole lines containing likely secrets rather than retaining a partial value.
        const bool secret = contains(line, "password") || contains(line, "token") ||
                            contains(line, "x-hm:") || contains(line, "mt:") ||
                            contains(line, "private key");
        if (secret) line = "[redacted]";
        size_t size = line.size();
        while (size && (line[size - 1] == '\n' || line[size - 1] == '\r')) --size;
        const bool truncated = size >= sizeof(entry.text);
        if (truncated) size = sizeof(entry.text) - 1;
        std::memcpy(entry.text, line.data(), size);
        if (truncated) std::memcpy(entry.text + size - 3, "...", 3);
        entry.text[size] = 0;
        lock_.clear(std::memory_order_release);
    }
    bool window(LogWindow& result) noexcept {
        if (lock_.test_and_set(std::memory_order_acquire)) return false;
        result = {next_ ? (next_ > capacity ? next_ - capacity + 1 : 1) : 0, next_,
                  dropped_.load(std::memory_order_relaxed)};
        lock_.clear(std::memory_order_release);
        return true;
    }
    bool read(uint64_t sequence, LogEntry& result) noexcept {
        if (!sequence || lock_.test_and_set(std::memory_order_acquire)) return false;
        const auto& entry = entries_[(sequence - 1) % capacity];
        const bool  found = entry.sequence == sequence;
        if (found) result = entry;
        lock_.clear(std::memory_order_release);
        return found;
    }

private:
    static bool contains(std::string_view value, std::string_view needle) noexcept {
        for (size_t i = 0; i + needle.size() <= value.size(); ++i) {
            size_t j{};
            for (; j < needle.size(); ++j) {
                char c = value[i + j];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
                if (c != needle[j]) break;
            }
            if (j == needle.size()) return true;
        }
        return false;
    }
    std::atomic_flag      lock_ = ATOMIC_FLAG_INIT;
    std::atomic<uint32_t> dropped_{};
    uint64_t              next_{};
    LogEntry              entries_[capacity]{};
};

inline RamLog ram_log;
inline uint64_t (*log_clock_ms)(){};
} // namespace supramatic::diagnostics
