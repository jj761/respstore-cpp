#include "zset_store.h"

long long ZsetStore::zadd(const std::string &key, const std::vector<std::pair<double, std::string>> &pairs)
{
    ZsetEntry &entry = store_[key]; // creates if missing
    long long added = 0;

    for (const auto &p : pairs)
    {
        double score = p.first;
        const std::string &member = p.second;

        auto it = entry.scores.find(member);
        if (it == entry.scores.end())
        {
            entry.scores.emplace(member, score);
            entry.sl.insert(score, member);
            ++added;
        }
        else if (it->second != score)
        {
            // Re-scoring an existing member: must relocate it in the skip
            // list (erase old (score, member), insert new) since SkipList's
            // ordering key is (score, member) together, not member alone.
            entry.sl.erase(it->second, member);
            entry.sl.insert(score, member);
            it->second = score;
        }
        // else: score unchanged, no-op (not counted, matches real Redis).
    }

    return added;
}

std::optional<double> ZsetStore::zscore(const std::string &key, const std::string &member) const
{
    auto key_it = store_.find(key);
    if (key_it == store_.end())
        return std::nullopt;
    auto member_it = key_it->second.scores.find(member);
    if (member_it == key_it->second.scores.end())
        return std::nullopt;
    return member_it->second;
}

std::optional<long long> ZsetStore::zrank(const std::string &key, const std::string &member) const
{
    auto key_it = store_.find(key);
    if (key_it == store_.end())
        return std::nullopt;
    auto member_it = key_it->second.scores.find(member);
    if (member_it == key_it->second.scores.end())
        return std::nullopt;

    auto rank = key_it->second.sl.getRank(member_it->second, member);
    if (!rank.has_value())
    {
        // Should be unreachable: every member in `scores` has a
        // corresponding (score, member) entry in `sl` by construction (zadd
        // keeps them in lockstep). Not treated as a normal "not found" case
        // if it ever happens -- surfaced as nullopt anyway since there's no
        // exception-safe way to signal "internal inconsistency" through this
        // interface, but worth noting this branch implies a bug elsewhere in
        // ZsetStore, not a legitimate "member has no rank" state.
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
        entry.scores.emplace(member, increment);
        entry.sl.insert(increment, member);
        return increment;
    }
    double new_score = it->second + increment;
    entry.sl.erase(it->second, member);
    entry.sl.insert(new_score, member);
    it->second = new_score;
    return new_score;
}

std::vector<std::pair<std::string, double>> ZsetStore::zrange(const std::string &key, long long start, long long stop) const
{
    std::vector<std::pair<std::string, double>> result;

    auto key_it = store_.find(key);
    if (key_it == store_.end())
        return result;

    long long len = static_cast<long long>(key_it->second.sl.length());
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

    result.reserve(static_cast<size_t>(stop - start + 1));
    for (long long rank = start; rank <= stop; ++rank)
    {
        const SkipListNode *node = key_it->second.sl.getByRank(static_cast<unsigned long>(rank));
        // Should be unreachable given the clamping above already bounds rank
        // to [0, len-1], same reasoning as the zrank nullopt branch.
        if (node == nullptr)
            break;
        result.emplace_back(node->member, node->score);
    }
    return result;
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