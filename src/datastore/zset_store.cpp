#include "zset_store.h"

ZsetStore::ZsetEntry *ZsetStore::find_valid(const std::string &key)
{
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return nullptr;
    }
    if (it->second.expires_at.has_value() &&
        std::chrono::steady_clock::now() >= *it->second.expires_at)
    {
        store_.erase(it);
        return nullptr;
    }
    return &it->second;
}

const ZsetStore::ZsetEntry *ZsetStore::find_valid(const std::string &key) const
{
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return nullptr;
    }
    if (it->second.expires_at.has_value() &&
        std::chrono::steady_clock::now() >= *it->second.expires_at)
    {
        // Const overload cannot erase. Same rationale as HashStore/ListStore:
        // an expired-but-not-yet-swept key is treated as absent for this
        // lookup, entry lingers until the next non-const access evicts it.
        return nullptr;
    }
    return &it->second;
}

long long ZsetStore::zadd(const std::string &key,
                          const std::vector<std::pair<double, std::string>> &pairs)
{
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
        }
        // same-score no-op: nothing to do.
    }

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

double ZsetStore::zincrby(const std::string &key, double increment, const std::string &member)
{
    find_valid(key); // evict if expired; no-op otherwise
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

bool ZsetStore::exists(const std::string &key) const
{
    return find_valid(key) != nullptr;
}

bool ZsetStore::del(const std::string &key)
{
    return store_.erase(key) > 0;
}

bool ZsetStore::expire(const std::string &key, long long seconds)
{
    ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    entry->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    return true;
}

long long ZsetStore::ttl(const std::string &key)
{
    ZsetEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return -2;
    }
    if (!entry->expires_at.has_value())
    {
        return -1;
    }
    auto remaining = *entry->expires_at - std::chrono::steady_clock::now();
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(remaining);
    if (secs.count() <= 0)
    {
        secs = std::chrono::seconds(1);
    }
    return secs.count();
}

void ZsetStore::for_each(const std::function<void(const std::string &, const ZsetEntry &)> &callback) const
{
    // Skip expired-but-not-yet-lazily-evicted entries, consistent with the
    // const find_valid() overload's treatment of expiry (it can't erase, but
    // it also never surfaces such an entry to a caller). This keeps for_each
    // (and therefore RDB save) from being the one path in this class where
    // an already-expired key is still observable. Note: this makes for_each
    // iterate *live* entries, not literally every entry in store_ -- the
    // yielded count can be less than store_.size().
    auto now = std::chrono::steady_clock::now();
    for (const auto &kv : store_)
    {
        if (kv.second.expires_at.has_value() && now >= *kv.second.expires_at)
        {
            continue;
        }
        callback(kv.first, kv.second);
    }
}

void ZsetStore::load_raw(const std::string &key,
                         const std::vector<std::pair<double, std::string>> &pairs,
                         std::optional<std::chrono::steady_clock::time_point> expires_at)
{
    ZsetEntry &entry = store_[key];
    for (const auto &pr : pairs)
    {
        double score = pr.first;
        const std::string &member = pr.second;
        entry.scores[member] = score;
        entry.sl.insert(score, member);
    }
    entry.expires_at = expires_at;
}