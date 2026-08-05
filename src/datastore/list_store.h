#pragma once

#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <chrono>
#include <functional>

// ListStore: backs LPUSH/RPUSH/LPOP/RPOP/LRANGE/LLEN.
// One ListEntry (deque + optional TTL) per key, stored in an unordered_map.
//
// Key lifecycle: a key only exists in the map while its deque is non-empty.
// Any operation that pops the last element erases the map entry. This
// matches real Redis semantics -- an empty list is not a value that exists,
// so LLEN/EXISTS-equivalent checks on a since-emptied key report "no key"
// rather than "a list of length 0". Mirrors HashStore's key-lifecycle
// convention (Phase 4, Session 5) for the same reason: consistency across
// datastore/*.h so command_dispatch.cpp treats all types uniformly.
//
// TTL support mirrors HashStore's pattern (unified keyspace/TTL effort):
// lazy eviction only via find_valid, no active sweep. Pushing onto an
// existing, non-expired key preserves that key's TTL; pushing onto a
// brand-new or just-expired key starts with no TTL.
struct ListEntry
{
    std::deque<std::string> items;
    std::optional<std::chrono::steady_clock::time_point> expires_at;
};

class ListStore
{
public:
    // Pushes value(s) onto the left (head) of the list at key, creating the
    // list if it doesn't exist. Multiple values are pushed one at a time in
    // the order given, meaning the last value in `values` ends up as the new
    // head (matches real Redis LPUSH's push order for multi-value calls).
    // Returns the list's length after the push.
    long long lpush(const std::string &key, const std::vector<std::string> &values);

    // Same as lpush but appends to the right (tail). Last value in `values`
    // ends up as the new tail.
    long long rpush(const std::string &key, const std::vector<std::string> &values);

    // Pops up to `count` elements from the left (head).
    //   - key missing entirely -> std::nullopt (caller sends null bulk or
    //     null array depending on whether a count was given at the protocol
    //     level; that distinction is not represented here since ListStore
    //     has no concept of "count was given" vs "count omitted" -- see
    //     command_dispatch.cpp for how the two RESP replies are chosen).
    //   - key exists, count > 0 -> vector of up to `count` popped elements,
    //     in pop order (head-first). May be shorter than `count` if the
    //     list has fewer elements. If this empties the list, the key is
    //     erased.
    //   - count == 0 -> empty vector, list untouched, key not erased.
    // Caller is responsible for rejecting negative counts before calling
    // (this function assumes count >= 0; asserts in debug builds otherwise
    // via the size_t cast contract -- see .cpp).
    std::optional<std::vector<std::string>> lpop(const std::string &key, long long count);

    // Same as lpop but pops from the right (tail).
    std::optional<std::vector<std::string>> rpop(const std::string &key, long long count);

    // Returns the elements from index `start` to `stop` inclusive, after
    // Redis-style index translation:
    //   - negative index i -> len + i (so -1 = last element)
    //   - start clamped to 0 if still negative after translation
    //   - stop clamped to len - 1 if it exceeds it
    //   - if start > stop or start >= len after clamping -> empty vector
    // Returns an empty vector (not an error) for a missing key.
    std::vector<std::string> lrange(const std::string &key, long long start, long long stop) const;

    // Returns the list's length, or 0 if the key doesn't exist.
    long long llen(const std::string &key) const;

    // True if the key currently holds a (non-empty, by construction) list.
    bool exists(const std::string &key) const;

    // True if key existed (expired-but-lingering counts) and was removed.
    bool del(const std::string &key);

    // False if key doesn't exist or is already expired. Otherwise sets the
    // key's TTL to `seconds` from now and returns true.
    bool expire(const std::string &key, long long seconds);

    // -2 if key doesn't exist. -1 if key exists with no TTL set. Otherwise
    // seconds remaining (minimum 1, per HashStore's truncation convention).
    long long ttl(const std::string &key);

    void for_each(const std::function<void(const std::string &key, const ListEntry &entry)> &callback) const;

    void load_raw(const std::string &key, const std::deque<std::string> &items_deque,
                  std::optional<std::chrono::steady_clock::time_point> expires_at);

private:
    std::unordered_map<std::string, ListEntry> store_;

    // Shared pop logic for lpop/rpop; `from_left` selects which end.
    std::optional<std::vector<std::string>> pop_impl(const std::string &key, long long count, bool from_left);

    ListEntry *find_valid(const std::string &key);
    const ListEntry *find_valid(const std::string &key) const;
};