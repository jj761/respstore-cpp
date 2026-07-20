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

long long ListStore::lpush(const std::string &key, const std::vector<std::string> &values)
{
    auto &dq = store_[key];
    for (const auto &v : values)
    {
        dq.push_front(v);
    }
    return static_cast<long long>(dq.size());
}

long long ListStore::rpush(const std::string &key, const std::vector<std::string> &values)
{
    auto &dq = store_[key];
    for (const auto &v : values)
    {
        dq.push_back(v);
    }
    return static_cast<long long>(dq.size());
}

std::optional<std::vector<std::string>> ListStore::pop_impl(const std::string &key, long long count, bool from_left)
{
    // Caller (command_dispatch.cpp) must reject negative counts before
    // reaching here -- this is a data-structure-level function, not a
    // protocol-validation one. Debug-build guard only.
    assert(count >= 0);

    auto it = store_.find(key);
    if (it == store_.end())
    {
        // Missing key: nullopt regardless of count, including count == 0.
        // Matches real Redis: LPOP/RPOP on a missing key is nil whether or
        // not a count was given.
        return std::nullopt;
    }

    auto &dq = it->second;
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
        store_.erase(it);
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
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return {};
    }

    const auto &dq = it->second;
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
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return 0;
    }
    return static_cast<long long>(it->second.size());
}

bool ListStore::exists(const std::string &key) const
{
    return store_.find(key) != store_.end();
}