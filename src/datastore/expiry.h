#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

// ---------------------------------------------------------------------------
// Expiry model (WP3).
//
// In memory, a key's deadline is an absolute time in MILLISECONDS on the
// steady clock. steady_clock is used deliberately: it never jumps when the
// wall clock is adjusted (NTP, manual changes), so a TTL always lasts as
// long as it says. It has no meaning across a restart, which is why every
// on-disk and on-the-wire form (AOF PXAT/PEXPIREAT records, RDB, replication)
// converts to absolute wall-clock milliseconds instead.
//
// Milliseconds in an int64_t rather than a std::chrono::time_point
// (nanoseconds): a nanosecond time_point overflows past ~292 years, which is
// how "EXPIRE k 9223372036854775807" used to wrap around and delete the key
// (F4). Milliseconds cover ~292 million years, and every addition below
// saturates instead of overflowing.
// ---------------------------------------------------------------------------

using Deadline = std::optional<int64_t>; // steady-clock ms; nullopt = no TTL

namespace expiry
{
    inline int64_t now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    inline int64_t saturating_add(int64_t a, int64_t b)
    {
        int64_t out = 0;
        if (__builtin_add_overflow(a, b, &out))
            return b > 0 ? std::numeric_limits<int64_t>::max() : std::numeric_limits<int64_t>::min();
        return out;
    }

    // Deadline `ms` milliseconds from now (ms <= 0 means already expired).
    inline int64_t deadline_after_ms(int64_t ms)
    {
        return saturating_add(now_ms(), ms);
    }

    inline bool expired(const Deadline &d, int64_t now)
    {
        return d.has_value() && now >= *d;
    }

    inline bool expired(const Deadline &d)
    {
        return d.has_value() && expired(d, now_ms());
    }

    // Milliseconds left before `d` (may be <= 0).
    inline int64_t remaining_ms(int64_t d)
    {
        return saturating_add(d, -now_ms());
    }

    // Redis rounds TTL to the nearest second: (ms + 500) / 1000. So a key
    // with 9.7 s left reports 10, and one with 0.3 s left reports 0.
    inline int64_t ms_to_ttl_seconds(int64_t ms)
    {
        return saturating_add(ms, 500) / 1000;
    }

    // Keys removed because their TTL passed, lazily or by the active sweep
    // (INFO stats expired_keys). Single-threaded, so a plain counter.
    inline uint64_t &expired_key_count()
    {
        static uint64_t count = 0;
        return count;
    }
} // namespace expiry
