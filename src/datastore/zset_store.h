#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <optional>
#include <utility>

#include "../skiplist.h"

class ZsetStore
{
public:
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

private:
    struct ZsetEntry
    {
        std::unordered_map<std::string, double> scores; // O(1) ZSCORE/existence lookup
        SkipList sl;                                    // ordered view for ZRANGE/ZRANK
    };

    std::unordered_map<std::string, ZsetEntry> store_;
};