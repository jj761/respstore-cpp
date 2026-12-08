#include "zset_store.h"

#include <cmath>

long long ZsetStore::zadd(const std::string &key,
                          const std::vector<std::pair<double, std::string>> &pairs,
                          long long *changed)
{
    long long rescored = 0;
    find_valid(key); // evict if expired; no-op otherwise
    ZsetEntry &entry = store_[key];
    long long added = 0;

    for (const auto &pr : pairs)
    {
        double score = pr.first;
        const std::string &member = pr.second;

        auto it = entry.scores.find(member);
        if (it == entry.scores.end())
        {
            entry.scores[member] = score;
            entry.sl.insert(score, member);
            ++added;
        }
        else if (it->second != score)
        {
            entry.sl.erase(it->second, member);
            entry.sl.insert(score, member);
            it->second = score;
            ++rescored;
        }
        // same-score no-op: nothing to do.
    }

    if (changed != nullptr)
        *changed = added + rescored;
    return added;
}

std::optional<double> ZsetStore::zscore(const std::string &key, const std::string &member) const
{
    const ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
        return std::nullopt;
    auto mit = entry->scores.find(member);
    if (mit == entry->scores.end())
        return std::nullopt;
    return mit->second;
}

std::optional<long long> ZsetStore::zrank(const std::string &key, const std::string &member) const
{
    const ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
        return std::nullopt;
    auto mit = entry->scores.find(member);
    if (mit == entry->scores.end())
        return std::nullopt;

    auto rank = entry->sl.getRank(mit->second, member);
    if (!rank.has_value())
    {
        // Should be unreachable given zadd/zincrby/zrem keep scores_ and sl_
        // in lockstep; if this ever triggers it implies an internal-
        // consistency bug in ZsetStore, not a legitimate not-found case.
        return std::nullopt;
    }
    return static_cast<long long>(rank.value());
}

std::optional<double> ZsetStore::zincrby(const std::string &key, double increment, const std::string &member)
{
    ZsetEntry *existing = find_valid(key); // also evicts if expired
    if (existing != nullptr)
    {
        auto old = existing->scores.find(member);
        if (old != existing->scores.end() && std::isnan(old->second + increment))
            return std::nullopt;
    }
    if (std::isnan(increment))
        return std::nullopt;
    ZsetEntry &entry = store_[key];
    auto it = entry.scores.find(member);
    if (it == entry.scores.end())
    {
        entry.scores[member] = increment;
        entry.sl.insert(increment, member);
        return increment;
    }
    double newScore = it->second + increment;
    entry.sl.erase(it->second, member);
    entry.sl.insert(newScore, member);
    it->second = newScore;
    return newScore;
}

std::vector<std::pair<std::string, double>> ZsetStore::zrange(const std::string &key,
                                                              long long start,
                                                              long long stop) const
{
    std::vector<std::pair<std::string, double>> result;
    const ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
        return result;

    long long len = static_cast<long long>(entry->sl.length());
    if (len == 0)
        return result;

    if (start < 0)
        start = len + start;
    if (stop < 0)
        stop = len + stop;
    if (start < 0)
        start = 0;
    if (stop > len - 1)
        stop = len - 1;
    if (start > stop || start >= len)
        return result;

    for (long long i = start; i <= stop; ++i)
    {
        const SkipListNode *node = entry->sl.getByRank(static_cast<unsigned long>(i));
        if (!node)
            break; // unreachable given bounds above; defensive only.
        result.emplace_back(node->member, node->score);
    }
    return result;
}

long long ZsetStore::zrem(const std::string &key, const std::vector<std::string> &members)
{
    ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
        return 0;

    long long removed = 0;

    for (const auto &member : members)
    {
        auto mit = entry->scores.find(member);
        if (mit == entry->scores.end())
            continue; // not present, silently skipped

        bool erased = entry->sl.erase(mit->second, member);
        // erased should always be true here given scores_/sl lockstep;
        // if it's ever false that's an internal-consistency bug, not a
        // legitimate not-found case -- still count the scores_ removal
        // either way since that's the source of truth for membership.
        (void)erased;
        entry->scores.erase(mit);
        ++removed;
    }

    // Direct consequence of zrem now existing: a zset key can become empty.
    // Erase it entirely once its last member is removed, matching the
    // HashStore/ListStore convention.
    if (entry->scores.empty())
    {
        store_.erase(key);
    }

    return removed;
}

long long ZsetStore::zcard(const std::string &key) const
{
    const ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
        return 0;
    return static_cast<long long>(entry->sl.length());
}

void ZsetStore::load_raw(const std::string &key,
                         const std::vector<std::pair<double, std::string>> &pairs,
                         Deadline expires_at)
{
    // Start from an empty entry even if the key was already present, so a
    // duplicate record in a snapshot replaces rather than merges.
    store_.erase(key);
    ZsetEntry &entry = store_[key];
    for (const auto &pr : pairs)
    {
        double score = pr.first;
        const std::string &member = pr.second;
        auto it = entry.scores.find(member);
        if (it != entry.scores.end())
        {
            entry.sl.erase(it->second, member);
            it->second = score;
        }
        else
        {
            entry.scores.emplace(member, score);
        }
        entry.sl.insert(score, member);
    }
    entry.expires_at = expires_at;
}
