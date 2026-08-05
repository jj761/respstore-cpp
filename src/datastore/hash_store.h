#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include <optional>
#include <chrono>
#include <functional>

struct HashEntry
{
    std::unordered_map<std::string, std::string> fields;
    std::optional<std::chrono::steady_clock::time_point> expires_at;
};

class HashStore
{
public:
    bool hset(const std::string &key, const std::string &field, const std::string &value);
    bool hget(const std::string &key, const std::string &field, std::string &out_value) const;
    size_t hdel(const std::string &key, const std::vector<std::string> &fields);
    bool hexists(const std::string &key, const std::string &field) const;
    std::vector<std::string> hgetall(const std::string &key) const;

    bool exists(const std::string &key) const;
    bool del(const std::string &key);
    bool expire(const std::string &key, long long seconds);
    long long ttl(const std::string &key);

    void for_each(const std::function<void(const std::string &key, const HashEntry &entry)> &callback) const;

    void load_raw(const std::string &key,
                  const std::unordered_map<std::string, std::string> &fields_map,
                  std::optional<std::chrono::steady_clock::time_point> expires_at);

private:
    std::unordered_map<std::string, HashEntry> store_;

    HashEntry *find_valid(const std::string &key);
    const HashEntry *find_valid(const std::string &key) const;
};