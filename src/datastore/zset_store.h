#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <optional>
#include <utility>
#include <chrono>
#include <functional>

#include "../skiplist.h"

class ZsetStore
{
public:
    struct ZsetEntry
    {
        std::unordered_map<std::string, double> scores; // O(1) ZSCORE/existence lookup
        SkipList sl;                                    // ordered view for ZRANGE/ZRANK
        std::optional<std::chrono::steady_clock::time_point> expires_at;
    };

    // Adds/updates members. Returns count of *newly added* members only
    // (re-scores of existing members update the score but are not counted,
    // matching real Redis's default, unflagged ZADD reply).
    long long zadd(const std::string &key,
                   const std::vector<std::pair<double, std::string>> &pairs);

    std::optional<double> zscore(const std::string &key, const std::string &member) const;

    // 0-based ascending rank.
    std::optional<long long> zrank(const std::string &key, const std::string &member) const;

    // Creates the key/member with score == increment if either doesn't exist yet
    // (matches real Redis). Always returns the new score.
    double zincrby(const std::string &key, double increment, const std::string &member);

    // Same Redis-style negative-index translation/clamping convention as
    // ListStore::lrange. Missing key -> empty vector, not an error.
    // Result ordered ascending by rank.
    std::vector<std::pair<std::string, double>> zrange(const std::string &key,
                                                       long long start,
                                                       long long stop) const;

    // Removes the given members from the zset. Returns count of members
    // actually removed (members not present are silently skipped, matching
    // real Redis's ZREM semantics). If the key becomes empty as a result,
    // the key itself is erased -- same convention as HashStore/ListStore.
    // Missing key -> 0, not an error.
    long long zrem(const std::string &key, const std::vector<std::string> &members);

    long long zcard(const std::string &key) const;
    bool exists(const std::string &key) const;

    // True if key existed (expired-but-lingering counts) and was removed.
    bool del(const std::string &key);

    // False if key doesn't exist or is already expired. Otherwise sets the
    // key's TTL to `seconds` from now and returns true.
    bool expire(const std::string &key, long long seconds);

    // -2 if key doesn't exist. -1 if key exists with no TTL set. Otherwise
    // seconds remaining (minimum 1, per HashStore/ListStore's truncation
    // convention).
    long long ttl(const std::string &key);

    void for_each(const std::function<void(const std::string &key, const ZsetEntry &entry)> &callback) const;

    void load_raw(const std::string &key,
                  const std::vector<std::pair<double, std::string>> &pairs,
                  std::optional<std::chrono::steady_clock::time_point> expires_at);

private:
    std::unordered_map<std::string, ZsetEntry> store_;

    ZsetEntry *find_valid(const std::string &key);
    const ZsetEntry *find_valid(const std::string &key) const;
};