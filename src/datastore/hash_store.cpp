#include "datastore/hash_store.h"

bool HashStore::hset(const std::string &key, const std::string &field, const std::string &value)
{
    auto &fields = store_[key]; // creates an empty inner map if key is new
    auto it = fields.find(field);
    if (it != fields.end())
    {
        it->second = value;
        return false; // overwrote an existing field
    }
    fields.emplace(field, value);
    return true; // brand new field
}

bool HashStore::hget(const std::string &key, const std::string &field, std::string &out_value) const
{
    auto key_it = store_.find(key);
    if (key_it == store_.end())
    {
        return false;
    }
    auto field_it = key_it->second.find(field);
    if (field_it == key_it->second.end())
    {
        return false;
    }
    out_value = field_it->second;
    return true;
}

size_t HashStore::hdel(const std::string &key, const std::vector<std::string> &fields)
{
    auto key_it = store_.find(key);
    if (key_it == store_.end())
    {
        return 0;
    }

    size_t removed = 0;
    for (const auto &field : fields)
    {
        removed += key_it->second.erase(field);
    }

    if (key_it->second.empty())
    {
        store_.erase(key_it); // no lingering empty hash, matches real Redis
    }

    return removed;
}

bool HashStore::hexists(const std::string &key, const std::string &field) const
{
    auto key_it = store_.find(key);
    if (key_it == store_.end())
    {
        return false;
    }
    return key_it->second.find(field) != key_it->second.end();
}

std::vector<std::string> HashStore::hgetall(const std::string &key) const
{
    std::vector<std::string> out;
    auto key_it = store_.find(key);
    if (key_it == store_.end())
    {
        return out; // empty vector -> "*0\r\n", not a missing-key nil
    }
    out.reserve(key_it->second.size() * 2);
    for (const auto &[field, value] : key_it->second)
    {
        out.push_back(field);
        out.push_back(value);
    }
    return out;
}