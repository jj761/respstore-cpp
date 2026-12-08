#pragma once
#include "datastore/keyed_store.h"

#include <string>

// ---------------------------------------------------------------------------
// ValueEntry / StringStore
//
// Backing store for string commands. Keyspace and TTL behavior (exists, del,
// expire/pexpire, persist, ttl/pttl, for_each, active expiry) comes from
// KeyedStore; see expiry.h for why deadlines are steady-clock milliseconds.
// ---------------------------------------------------------------------------
struct ValueEntry
{
    std::string value;
    Deadline expires_at;
};

class StringStore : public KeyedStore<ValueEntry>
{
public:
    // Always establishes a fresh entry: any previous TTL is replaced by
    // `expires_at` (nullopt = no TTL). Matches SET's default behavior.
    void set(const std::string &key, const std::string &value, Deadline expires_at = std::nullopt);

    // SET ... KEEPTTL: replaces the value but keeps an existing TTL.
    void set_keep_ttl(const std::string &key, const std::string &value);

    // False if the key is missing or has lazily expired (expired entries
    // are erased as a side effect of the lookup).
    bool get(const std::string &key, std::string &out_value);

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

    void load_raw(const std::string &key, const std::string &value, Deadline expires_at);
};
