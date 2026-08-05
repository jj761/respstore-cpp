#include "datastore/string_store.h"
#include <charconv>
#include <limits>

ValueEntry *
StringStore::find_valid(const std::string &key)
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

void StringStore::set(const std::string &key, const std::string &value,
                      std::optional<std::chrono::steady_clock::time_point> expires_at)
{
    ValueEntry entry;
    entry.value = value;
    entry.expires_at = expires_at;
    store_[key] = std::move(entry);
}

bool StringStore::get(const std::string &key, std::string &out_value)
{
    ValueEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    out_value = entry->value;
    return true;
}

bool StringStore::exists(const std::string &key)
{
    return find_valid(key) != nullptr;
}

bool StringStore::del(const std::string &key)
{
    return store_.erase(key) > 0;
}

bool StringStore::expire(const std::string &key, long long seconds)
{
    ValueEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    entry->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    return true;
}

long long StringStore::ttl(const std::string &key)
{
    ValueEntry *entry = find_valid(key);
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

bool StringStore::incr_by(const std::string &key, long long delta, long long &out_result, std::string &out_error)
{
    ValueEntry *entry = find_valid(key);
    long long current = 0;

    if (entry != nullptr)
    {
        const std::string &s = entry->value;
        auto parse_result = std::from_chars(s.data(), s.data() + s.size(), current);
        if (parse_result.ec != std::errc() || parse_result.ptr != s.data() + s.size())
        {
            out_error = "ERR value is not an integer or out of range";
            return false;
        }
    }

    if ((delta > 0 && current > std::numeric_limits<long long>::max() - delta) ||
        (delta < 0 && current < std::numeric_limits<long long>::min() - delta))
    {
        out_error = "ERR increment or decrement would overflow";
        return false;
    }

    current += delta;

    if (entry != nullptr)
    {
        entry->value = std::to_string(current); // TTL untouched
    }
    else
    {
        store_[key] = ValueEntry{std::to_string(current), std::nullopt};
    }

    out_result = current;
    return true;
}

size_t StringStore::append(const std::string &key, const std::string &suffix)
{
    ValueEntry *entry = find_valid(key);
    if (entry != nullptr)
    {
        entry->value += suffix; // TTL untouched
        return entry->value.size();
    }
    store_[key] = ValueEntry{suffix, std::nullopt};
    return suffix.size();
}

size_t StringStore::strlen_of(const std::string &key)
{
    ValueEntry *entry = find_valid(key);
    return entry == nullptr ? 0 : entry->value.size();
}

void StringStore::for_each(const std::function<void(const std::string &, const ValueEntry &)> &callback) const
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

void StringStore::load_raw(const std::string &key, const std::string &value,
                           std::optional<std::chrono::steady_clock::time_point> expires_at)
{
    store_[key] = ValueEntry{value, expires_at};
}