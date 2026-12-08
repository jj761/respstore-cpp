#include "datastore/hash_store.h"

bool HashStore::hset(const std::string &key, const std::string &field, const std::string &value)
{
    HashEntry *existing = find_valid(key);
    if (existing == nullptr)
    {
        HashEntry &entry = store_[key];
        entry.expires_at = std::nullopt;
        entry.fields[field] = value;
        return true;
    }

    auto it = existing->fields.find(field);
    if (it != existing->fields.end())
    {
        it->second = value;
        return false;
    }
    existing->fields.emplace(field, value);
    return true;
}

bool HashStore::hget(const std::string &key, const std::string &field, std::string &out_value) const
{
    const HashEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    auto field_it = entry->fields.find(field);
    if (field_it == entry->fields.end())
    {
        return false;
    }
    out_value = field_it->second;
    return true;
}

size_t HashStore::hdel(const std::string &key, const std::vector<std::string> &fields)
{
    HashEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return 0;
    }

    size_t removed = 0;
    for (const auto &field : fields)
    {
        removed += entry->fields.erase(field);
    }

    if (entry->fields.empty())
    {
        store_.erase(key);
    }

    return removed;
}

bool HashStore::hexists(const std::string &key, const std::string &field) const
{
    const HashEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    return entry->fields.find(field) != entry->fields.end();
}

std::vector<std::string> HashStore::hgetall(const std::string &key) const
{
    std::vector<std::string> out;
    const HashEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return out;
    }
    out.reserve(entry->fields.size() * 2);
    for (const auto &[field, value] : entry->fields)
    {
        out.push_back(field);
        out.push_back(value);
    }
    return out;
}

long long HashStore::hlen(const std::string &key) const
{
    const HashEntry *entry = find_valid(key);
    return entry == nullptr ? 0 : static_cast<long long>(entry->fields.size());
}

void HashStore::load_raw(const std::string &key,
                         const std::unordered_map<std::string, std::string> &fields_map,
                         Deadline expires_at)
{
    HashEntry &entry = store_[key];
    entry.fields = fields_map;
    entry.expires_at = expires_at;
}
