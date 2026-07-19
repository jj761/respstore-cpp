#pragma once
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// HashStore
//
// Backing store for Phase 4 hash commands (HSET, HGET, HDEL, HGETALL,
// HEXISTS), per the plan: std::unordered_map<std::string,
// std::unordered_map<std::string, std::string>>.
//
// No TTL support. Unlike StringStore, this store has no per-key expiry
// concept at all -- EXPIRE/TTL in this codebase are wired directly to
// g_string_store in command_dispatch.cpp, not to a shared/generic keyspace.
// A hash key created here is invisible to EXPIRE/TTL as things stand. This
// is a real, current limitation, not an oversight introduced here -- there
// is no unified keyspace anywhere yet, and unifying string/hash/list/zset
// under one expiring keyspace is out of scope for Phase 4 as specified.
// Flagging it here so it isn't rediscovered as a surprise later.
//
// Empty-hash cleanup: when HDEL removes a hash's last field, the outer key
// is erased entirely -- a hash with zero fields does not linger as an empty
// container. This matches real Redis behavior and is what HEXISTS/HGETALL
// below assume ("missing key" and "hash with zero fields" are the same
// observable state).
// ---------------------------------------------------------------------------
class HashStore
{
public:
    // Sets a single field to value within the hash at key. Creates the hash
    // if key doesn't exist yet. Returns true if this added a brand new
    // field, false if it overwrote an existing field's value. (HSET's RESP
    // reply is the count of *new* fields added across a call, per real
    // Redis -- the command_dispatch layer sums this across multiple
    // field/value pairs; this method itself only ever touches one field.)
    bool hset(const std::string &key, const std::string &field, const std::string &value);

    // False if the hash doesn't exist, or exists but doesn't have field.
    bool hget(const std::string &key, const std::string &field, std::string &out_value) const;

    // Removes fields from the hash at key. Returns the number of fields
    // actually removed (fields that didn't exist are simply not counted,
    // not an error). If this empties the hash, key itself is erased.
    size_t hdel(const std::string &key, const std::vector<std::string> &fields);

    bool hexists(const std::string &key, const std::string &field) const;

    // Flat field,value,field,value,... in unspecified order (unordered_map
    // iteration order). Empty vector if key doesn't exist -- the command
    // layer encodes that as RESP "*0\r\n", not a null array, matching real
    // Redis's HGETALL-on-missing-key behavior.
    std::vector<std::string> hgetall(const std::string &key) const;

private:
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> store_;
};