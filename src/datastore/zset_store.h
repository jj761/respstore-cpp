#ifndef RESPSTORE_ZSET_STORE_H
#define RESPSTORE_ZSET_STORE_H

#include <string>
#include <vector>
#include <utility>
#include <optional>
#include <unordered_map>
#include "../skiplist.h"

// Backing store for Phase 4's sorted-set commands: ZADD, ZRANGE, ZSCORE,
// ZRANK, ZINCRBY. Deliberately does NOT implement ZREM/ZCARD-as-a-command/etc
// -- only the five the plan specifies. See the handover discussion this was
// introduced with for why that's an explicit scope decision, not an
// oversight: with no ZREM, no code path here ever needs to erase a key once
// created, so (unlike HashStore/ListStore) there is no empty-key-erasure
// logic in this class at all.
class ZsetStore
{
public:
    // Adds/updates members. `pairs` is (score, member) in the order given.
    // Returns the count of members that were newly added (did not already
    // exist in the key) -- matches real Redis's default ZADD reply. Members
    // that already existed have their score updated but are NOT counted,
    // same as real Redis without the CH flag (CH is not implemented).
    long long zadd(const std::string &key, const std::vector<std::pair<double, std::string>> &pairs);

    // nullopt if the key or member doesn't exist.
    std::optional<double> zscore(const std::string &key, const std::string &member) const;

    // 0-based ascending rank (lowest score = rank 0). nullopt if the key or
    // member doesn't exist.
    std::optional<long long> zrank(const std::string &key, const std::string &member) const;

    // Increments member's score by `increment`, creating the key/member with
    // score == increment if either doesn't exist yet. Returns the new score.
    double zincrby(const std::string &key, double increment, const std::string &member);

    // Redis-style rank-index translation, same convention as ListStore::lrange:
    // negative index i -> len + i (-1 == last by rank); start clamped to 0;
    // stop clamped to len-1; start > stop or start >= len -> empty. Missing
    // key -> empty vector, not an error. Result is ordered ascending by rank
    // (lowest score first, ties lexicographic by member).
    std::vector<std::pair<std::string, double>> zrange(const std::string &key, long long start, long long stop) const;

    long long zcard(const std::string &key) const;
    bool exists(const std::string &key) const;

private:
    struct ZsetEntry
    {
        std::unordered_map<std::string, double> scores; // O(1) ZSCORE / existence check
        SkipList sl;                                    // ordered view for ZRANGE / ZRANK
    };

    std::unordered_map<std::string, ZsetEntry> store_;
};

#endif