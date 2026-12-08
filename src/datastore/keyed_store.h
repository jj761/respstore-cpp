#pragma once

#include "datastore/expiry.h"

#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// KeyedStore<Entry>: the keyspace and TTL behavior shared by all four stores.
//
// Originally each store carried its own copy of find_valid, exists, del,
// expire, ttl and the expired-entry skip in for_each; the copies had already
// drifted (comments said "rounded up", code truncated). They now live here
// once. Entry only needs a `Deadline expires_at` member.
//
// Expiry is lazy: an expired entry is erased the first time a non-const
// lookup touches it. The const lookup cannot erase, so it just reports the
// key as absent and leaves the entry for the next non-const access (or the
// active-expiry sweep, see expire_some()).
// ---------------------------------------------------------------------------
template <typename Entry>
class KeyedStore
{
public:
    bool exists(const std::string &key) const { return find_valid(key) != nullptr; }

    // Unconditional erase. True if a key (even an expired one) was removed.
    bool del(const std::string &key) { return store_.erase(key) > 0; }

    // Relative TTLs. A value <= 0 makes the key expire immediately. Return
    // false (no-op) if the key does not exist.
    bool expire(const std::string &key, long long seconds)
    {
        long long ms = 0;
        if (__builtin_mul_overflow(seconds, 1000LL, &ms))
            ms = seconds > 0 ? std::numeric_limits<long long>::max() : std::numeric_limits<long long>::min();
        return pexpire(key, ms);
    }

    bool pexpire(const std::string &key, long long ms)
    {
        Entry *e = find_valid(key);
        if (e == nullptr)
            return false;
        e->expires_at = expiry::deadline_after_ms(ms);
        return true;
    }

    // Removes the TTL. True only if the key existed and had one.
    bool persist(const std::string &key)
    {
        Entry *e = find_valid(key);
        if (e == nullptr || !e->expires_at.has_value())
            return false;
        e->expires_at.reset();
        return true;
    }

    // -2 if the key does not exist, -1 if it has no TTL, else milliseconds left.
    long long pttl(const std::string &key)
    {
        Entry *e = find_valid(key);
        if (e == nullptr)
            return -2;
        if (!e->expires_at.has_value())
            return -1;
        int64_t ms = expiry::remaining_ms(*e->expires_at);
        return ms < 0 ? 0 : ms;
    }

    // -2 / -1 as for pttl, else seconds left rounded to the nearest second.
    long long ttl(const std::string &key)
    {
        long long ms = pttl(key);
        return ms < 0 ? ms : expiry::ms_to_ttl_seconds(ms);
    }

    // Visits every live (non-expired) entry.
    void for_each(const std::function<void(const std::string &key, const Entry &entry)> &callback) const
    {
        int64_t now = expiry::now_ms();
        for (const auto &kv : store_)
        {
            if (expiry::expired(kv.second.expires_at, now))
                continue;
            callback(kv.first, kv.second);
        }
    }

    // Number of entries, including expired ones not yet evicted (as Redis's
    // DBSIZE does; the active sweep keeps that window short).
    size_t size() const { return store_.size(); }

    // Entries that carry a TTL (INFO keyspace "expires"). Linear scan: INFO
    // is not a hot path, and a separate counter would have to be kept in
    // sync by every store method that touches expires_at.
    size_t count_with_ttl() const
    {
        size_t n = 0;
        for (const auto &kv : store_)
            if (kv.second.expires_at.has_value())
                ++n;
        return n;
    }

    void clear() { store_.clear(); }

    // Live keys, for KEYS/SCAN-style commands.
    void collect_keys(std::vector<std::string> &out) const
    {
        int64_t now = expiry::now_ms();
        for (const auto &kv : store_)
            if (!expiry::expired(kv.second.expires_at, now))
                out.push_back(kv.first);
    }

    // Active expiry: examines up to roughly `budget` entries, bucket by
    // bucket starting where the previous call stopped, and erases the
    // expired ones. Returns how many were erased. Bounded work per call keeps the
    // event loop responsive however many keys exist.
    size_t expire_some(size_t budget, size_t &examined)
    {
        size_t erased = 0;
        examined = 0;
        if (store_.empty())
            return 0;
        int64_t now = expiry::now_ms();
        // Iterate bucket by bucket from a rotating cursor. Buckets give a
        // stable position to resume from even though erasing invalidates
        // iterators (rehashing only happens on insert, not on erase).
        size_t buckets = store_.bucket_count();
        size_t visited_buckets = 0;
        while (examined < budget && visited_buckets < buckets)
        {
            if (sweep_cursor_ >= buckets)
                sweep_cursor_ = 0;
            std::vector<std::string> dead;
            for (auto it = store_.begin(sweep_cursor_); it != store_.end(sweep_cursor_); ++it)
            {
                ++examined;
                if (expiry::expired(it->second.expires_at, now))
                    dead.push_back(it->first);
            }
            for (const auto &k : dead)
                store_.erase(k);
            erased += dead.size();
            expiry::expired_key_count() += dead.size();
            ++sweep_cursor_;
            ++visited_buckets;
        }
        return erased;
    }

protected:
    // Lazy-expiry-aware lookup: erases and returns nullptr if expired.
    Entry *find_valid(const std::string &key)
    {
        auto it = store_.find(key);
        if (it == store_.end())
            return nullptr;
        if (expiry::expired(it->second.expires_at))
        {
            store_.erase(it);
            ++expiry::expired_key_count();
            return nullptr;
        }
        return &it->second;
    }

    const Entry *find_valid(const std::string &key) const
    {
        auto it = store_.find(key);
        if (it == store_.end())
            return nullptr;
        if (expiry::expired(it->second.expires_at))
            return nullptr;
        return &it->second;
    }

    std::unordered_map<std::string, Entry> store_;

private:
    size_t sweep_cursor_ = 0;
};
