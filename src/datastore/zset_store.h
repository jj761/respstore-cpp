#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <optional>
#include <utility>
#include "datastore/keyed_store.h"
#include "skiplist.h"

class ZsetStore;

struct ZsetEntry
{
    std::unordered_map<std::string, double> scores; // O(1) ZSCORE/existence lookup
    SkipList sl;                                    // ordered view for ZRANGE/ZRANK
    Deadline expires_at;
};

// Sorted sets. Scores are never NaN: the command layer rejects NaN input and
// NaN results (inf + -inf) before they get here, because NaN compares
// unequal to everything, including itself, which would corrupt the skiplist
// order and make members impossible to find or remove (F3).
class ZsetStore : public KeyedStore<ZsetEntry>
{
public:
    // Kept as a nested name for existing code that says ZsetStore::ZsetEntry.
    using ZsetEntry = ::ZsetEntry;

    // Adds/updates members. Returns count of *newly added* members only
    // (re-scores of existing members update the score but are not counted,
    // matching real Redis's default, unflagged ZADD reply).
    // If `changed` is non-null it receives added + re-scored members (what
    // ZADD CH reports, and what decides whether anything needs logging).
    long long zadd(const std::string &key,
                   const std::vector<std::pair<double, std::string>> &pairs,
                   long long *changed = nullptr);

    std::optional<double> zscore(const std::string &key, const std::string &member) const;

    // 0-based ascending rank.
    std::optional<long long> zrank(const std::string &key, const std::string &member) const;

    // Creates the key/member with score == increment if either doesn't exist yet
    // (matches real Redis). Returns the new score, or nullopt WITHOUT changing
    // anything if the result would be NaN (e.g. inf + -inf).
    std::optional<double> zincrby(const std::string &key, double increment, const std::string &member);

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

    void load_raw(const std::string &key,
                  const std::vector<std::pair<double, std::string>> &pairs,
                  Deadline expires_at);

};