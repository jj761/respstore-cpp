#pragma once
#include <string>
#include <unordered_map>
#include <optional>
#include <chrono>
#include <functional>

// ---------------------------------------------------------------------------
// ValueEntry / StringStore
//
// Backing store for Phase 2 string commands. TTL uses
// std::chrono::steady_clock deliberately: steady_clock cannot go backwards
// or jump due to NTP/manual clock adjustment, which matters for correctness
// of expiry comparisons. This does mean expires_at has no defined
// relationship to wall-clock time -- fine for Phase 2 (in-memory only), but
// Phase 5 (persistence) will need to convert to an absolute wall-clock
// timestamp when writing TTLs to RDB/AOF. Flagged here so it isn't
// rediscovered as a surprise in Phase 5.
// ---------------------------------------------------------------------------
struct ValueEntry
{
    std::string value;
    std::optional<std::chrono::steady_clock::time_point> expires_at;
};

class StringStore
{
public:
    // Always establishes a fresh entry: any previous TTL is discarded unless
    // expires_at is explicitly passed. Matches SET's real-Redis default
    // behavior. No KEEPTTL support -- documented limitation.
    void set(const std::string &key, const std::string &value,
             std::optional<std::chrono::steady_clock::time_point> expires_at = std::nullopt);

    // False if the key is missing or has lazily expired (expired entries
    // are erased as a side effect of the lookup).
    bool get(const std::string &key, std::string &out_value);

    bool exists(const std::string &key);

    // Unconditional erase. Returns true if a key was actually removed.
    bool del(const std::string &key);

    // Sets a TTL on an existing, non-expired key. Returns false (no-op) if
    // the key does not exist. Note: a non-positive seconds value produces a
    // TTL already in the past, which the *next* access will lazily evict --
    // this is a deliberate simplification (lazy, not eager, deletion on
    // EXPIRE with seconds <= 0), documented here rather than special-cased.
    bool expire(const std::string &key, long long seconds);

    // -2 if the key does not exist, -1 if it exists with no TTL, otherwise
    // seconds remaining (rounded up so a key with e.g. 400ms left reports 1,
    // not 0, while it is still genuinely valid).
    long long ttl(const std::string &key);

    // Increments/decrements (negative delta) the integer value at key.
    // Preserves any existing TTL. Creates the key with baseline 0 if
    // missing. False + out_error set if the existing value isn't a valid
    // integer, or the operation would overflow a signed 64-bit integer.
    bool incr_by(const std::string &key, long long delta, long long &out_result, std::string &out_error);

    // Appends suffix to the existing value, or creates the key fresh (no
    // TTL) if missing. Preserves any existing TTL on an existing key.
    // Returns the value's length after the append.
    size_t append(const std::string &key, const std::string &suffix);

    // 0 if the key does not exist.
    size_t strlen_of(const std::string &key);

    void for_each(const std::function<void(const std::string &key, const ValueEntry &entry)> &callback) const;

    void load_raw(const std::string &key, const std::string &value,
                  std::optional<std::chrono::steady_clock::time_point> expires_at);

private:
    std::unordered_map<std::string, ValueEntry> store_;

    // Lazy-expiry-aware lookup: erases and returns nullptr if expired.
    ValueEntry *find_valid(const std::string &key);
};