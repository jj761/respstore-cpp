#include "datastore/hash_store.h"

HashEntry *HashStore::find_valid(const std::string &key)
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
const HashEntry *
HashStore::find_valid(const std::string &key) const
{
    auto it = store_.find(key);
    if (it == store_.end())
    {
        return nullptr;
    }
    if (it->second.expires_at.has_value() &&
        std::chrono::steady_clock::now() >= *it->second.expires_at)
    {
        return nullptr;
    }
    return &it->second;
}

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

bool HashStore::exists(const std::string &key) const
{
    return find_valid(key) != nullptr;
}

bool HashStore::del(const std::string &key)
{
    return store_.erase(key) > 0;
}

bool HashStore::expire(const std::string &key, long long seconds)
{
    HashEntry *entry = find_valid(key);
    if (entry == nullptr)
    {
        return false;
    }
    entry->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    return true;
}

long long HashStore::ttl(const std::string &key)
{
    HashEntry *entry = find_valid(key);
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

void HashStore::for_each(const std::function<void(const std::string &, const HashEntry &)> &callback) const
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

void HashStore::load_raw(const std::string &key,
                         const std::unordered_map<std::string, std::string> &fields_map,
                         std::optional<std::chrono::steady_clock::time_point> expires_at)
{
    HashEntry &entry = store_[key];
    entry.fields = fields_map;
    entry.expires_at = expires_at;
}