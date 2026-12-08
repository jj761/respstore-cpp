#include "datastore/string_store.h"
#include <charconv>
#include <limits>

void StringStore::set(const std::string &key, const std::string &value, Deadline expires_at)
{
    ValueEntry &entry = store_[key];
    entry.value = value;
    entry.expires_at = expires_at;
}

void StringStore::set_keep_ttl(const std::string &key, const std::string &value)
{
    ValueEntry *existing = find_valid(key);
    if (existing != nullptr)
    {
        existing->value = value;
        return;
    }
    set(key, value);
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

bool StringStore::incr_by(const std::string &key, long long delta, long long &out_result, std::string &out_error)
{
    ValueEntry *entry = find_valid(key);
    long long current = 0;

    if (entry != nullptr)
    {
        const std::string &s = entry->value;
        auto parse_result = std::from_chars(s.data(), s.data() + s.size(), current);
        if (s.empty() || parse_result.ec != std::errc() || parse_result.ptr != s.data() + s.size())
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

void StringStore::load_raw(const std::string &key, const std::string &value, Deadline expires_at)
{
    store_[key] = ValueEntry{value, expires_at};
}
