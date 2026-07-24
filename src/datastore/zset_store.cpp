#include "zset_store.h"

long long ZsetStore::zadd(const std::string &key,
                          const std::vector<std::pair<double, std::string>> &pairs)
{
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
        }
        // same-score no-op: nothing to do.
    }

    return added;
}

std::optional<double> ZsetStore::zscore(const std::string &key, const std::string &member) const
{
    auto it = store_.find(key);
    if (it == store_.end())
        return std::nullopt;
    auto mit = it->second.scores.find(member);
    if (mit == it->second.scores.end())
        return std::nullopt;
    return mit->second;
}

std::optional<long long> ZsetStore::zrank(const std::string &key, const std::string &member) const
{
    auto it = store_.find(key);
    if (it == store_.end())
        return std::nullopt;
    auto mit = it->second.scores.find(member);
    if (mit == it->second.scores.end())
        return std::nullopt;

    auto rank = it->second.sl.getRank(mit->second, member);
    if (!rank.has_value())
    {
        // Should be unreachable given zadd/zincrby/zrem keep scores_ and sl_
        // in lockstep; if this ever triggers it implies an internal-
        // consistency bug in ZsetStore, not a legitimate not-found case.
        return std::nullopt;
    }
    return static_cast<long long>(rank.value());
}

double ZsetStore::zincrby(const std::string &key, double increment, const std::string &member)
{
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
    auto it = store_.find(key);
    if (it == store_.end())
        return result;

    long long len = static_cast<long long>(it->second.sl.length());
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
        const SkipListNode *node = it->second.sl.getByRank(static_cast<unsigned long>(i));
        if (!node)
            break; // unreachable given bounds above; defensive only.
        result.emplace_back(node->member, node->score);
    }
    return result;
}

long long ZsetStore::zrem(const std::string &key, const std::vector<std::string> &members)
{
    auto it = store_.find(key);
    if (it == store_.end())
        return 0;

    ZsetEntry &entry = it->second;
    long long removed = 0;

    for (const auto &member : members)
    {
        auto mit = entry.scores.find(member);
        if (mit == entry.scores.end())
            continue; // not present, silently skipped

        bool erased = entry.sl.erase(mit->second, member);
        // erased should always be true here given scores_/sl lockstep;
        // if it's ever false that's an internal-consistency bug, not a
        // legitimate not-found case -- still count the scores_ removal
        // either way since that's the source of truth for membership.
        (void)erased;
        entry.scores.erase(mit);
        ++removed;
    }

    // Direct consequence of zrem now existing: a zset key can become empty.
    // Erase it entirely once its last member is removed, matching the
    // HashStore/ListStore convention.
    if (entry.scores.empty())
    {
        store_.erase(it);
    }

    return removed;
}

long long ZsetStore::zcard(const std::string &key) const
{
    auto it = store_.find(key);
    if (it == store_.end())
        return 0;
    return static_cast<long long>(it->second.sl.length());
}

bool ZsetStore::exists(const std::string &key) const
{
    return store_.find(key) != store_.end();
}