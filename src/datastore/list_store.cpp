#include "list_store.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace
{
    // Redis-style index translation for LRANGE. Returns the clamped
    // [start, stop] pair, or std::nullopt if the resulting range is empty
    // (start > stop, or start >= len, after clamping).
    std::optional<std::pair<long long, long long>> translate_range(
        long long start, long long stop, long long len)
    {
        if (len == 0)
        {
            return std::nullopt;
        }

        if (start < 0)
        {
            start = len + start;
        }
        if (stop < 0)
        {
            stop = len + stop;
        }

        if (start < 0)
        {
            start = 0;
        }
        if (stop > len - 1)
        {
            stop = len - 1;
        }

        if (start > stop || start >= len)
        {
            return std::nullopt;
        }

        return std::make_pair(start, stop);
    }
} // namespace

ListEntry *ListStore::find_valid(const std::string &key)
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

const ListEntry *ListStore::find_valid(const std::string &key) const
{
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return nullptr;
    }
    if (it->second.expires_at.has_value() &&
        std::chrono::steady_clock::now() >= *it->second.expires_at)
    {
        // Const overload cannot erase. See HashStore's identical const
        // find_valid for the same rationale: an expired-but-not-yet-swept
        // key is treated as absent for this lookup, entry lingers until
        // the next non-const access evicts it.
        return nullptr;
    }
    return &it->second;
}

long long ListStore::lpush(const std::string &key, const std::vector<std::string> &values)
{
    find_valid(key); // evict if expired; no-op otherwise
    auto &entry = store_[key];
    for (const auto &v : values)
    {
        entry.items.push_front(v);
    }
    return static_cast<long long>(entry.items.size());
}

long long ListStore::rpush(const std::string &key, const std::vector<std::string> &values)
{
    find_valid(key); // evict if expired; no-op otherwise
    auto &entry = store_[key];
    for (const auto &v : values)
    {
        entry.items.push_back(v);
    }
    return static_cast<long long>(entry.items.size());
}

std::optional<std::vector<std::string>> ListStore::pop_impl(const std::string &key, long long count, bool from_left)
{
    // Caller (command_dispatch.cpp) must reject negative counts before
    // reaching here -- this is a data-structure-level function, not a
    // protocol-validation one. Debug-build guard only.
    assert(count >= 0);

    ListEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        // Missing (or expired) key: nullopt regardless of count, including
        // count == 0. Matches real Redis: LPOP/RPOP on a missing key is nil
        // whether or not a count was given.
        return std::nullopt;
    }

    auto &dq = entry->items;
    std::vector<std::string> result;
    long long to_pop = std::min<long long>(count, static_cast<long long>(dq.size()));
    result.reserve(static_cast<size_t>(to_pop));

    for (long long i = 0; i < to_pop; ++i)
    {
        if (from_left)
        {
            result.push_back(std::move(dq.front()));
            dq.pop_front();
        }
        else
        {
            result.push_back(std::move(dq.back()));
            dq.pop_back();
        }
    }

    if (dq.empty())
    {
        store_.erase(key);
    }

    return result;
}

std::optional<std::vector<std::string>> ListStore::lpop(const std::string &key, long long count)
{
    return pop_impl(key, count, /*from_left=*/true);
}

std::optional<std::vector<std::string>> ListStore::rpop(const std::string &key, long long count)
{
    return pop_impl(key, count, /*from_left=*/false);
}

std::vector<std::string> ListStore::lrange(const std::string &key, long long start, long long stop) const
{
    const ListEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return {};
    }

    const auto &dq = entry->items;
    auto range = translate_range(start, stop, static_cast<long long>(dq.size()));
    if (!range)
    {
        return {};
    }

    std::vector<std::string> result;
    result.reserve(static_cast<size_t>(range->second - range->first + 1));
    for (long long i = range->first; i <= range->second; ++i)
    {
        result.push_back(dq[static_cast<size_t>(i)]);
    }
    return result;
}

long long ListStore::llen(const std::string &key) const
{
    const ListEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return 0;
    }
    return static_cast<long long>(entry->items.size());
}

bool ListStore::exists(const std::string &key) const
{
    return find_valid(key) != nullptr;
}

bool ListStore::del(const std::string &key)
{
    return store_.erase(key) > 0;
}

bool ListStore::expire(const std::string &key, long long seconds)
{
    ListEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    entry->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    return true;
}

long long ListStore::ttl(const std::string &key)
{
    ListEntry *entry = find_valid(key);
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

void ListStore::for_each(const std::function<void(const std::string &, const ListEntry &)> &callback) const
{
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

void ListStore::load_raw(const std::string &key, const std::deque<std::string> &items_deque,
                         std::optional<std::chrono::steady_clock::time_point> expires_at)
{
    ListEntry &entry = store_[key];
    entry.items = items_deque;
    entry.expires_at = expires_at;
}