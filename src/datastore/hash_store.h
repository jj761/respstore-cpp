#pragma once
#include "datastore/keyed_store.h"

#include <string>
#include <unordered_map>
#include <vector>

// HashStore: backs HSET/HGET/HDEL/HGETALL/HEXISTS/HLEN/HMGET. A key exists
// only while its hash has at least one field (an emptied hash is erased),
// matching Redis. TTL behavior comes from KeyedStore: adding or overwriting
// fields keeps an existing key's TTL; a brand-new key starts without one.
struct HashEntry
{
    std::unordered_map<std::string, std::string> fields;
    Deadline expires_at;
};

class HashStore : public KeyedStore<HashEntry>
{
public:
    // True if `field` is new (Redis's HSET counts only new fields).
    bool hset(const std::string &key, const std::string &field, const std::string &value);
    bool hget(const std::string &key, const std::string &field, std::string &out_value) const;
    size_t hdel(const std::string &key, const std::vector<std::string> &fields);
    bool hexists(const std::string &key, const std::string &field) const;
    std::vector<std::string> hgetall(const std::string &key) const;
    long long hlen(const std::string &key) const;

    void load_raw(const std::string &key,
                  const std::unordered_map<std::string, std::string> &fields_map,
                  Deadline expires_at);
};
