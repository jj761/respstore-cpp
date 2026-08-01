#include "command_dispatch.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <unordered_map>

namespace
{

    StringStore g_string_store;
    HashStore g_hash_store;
    ListStore g_list_store;
    ZsetStore g_zset_store;

    // Cross-type keyspace lookup for DEL/EXISTS/EXPIRE/TTL/TYPE.
    //
    // The four stores are independent maps -- nothing prevents the same key
    // string from existing in more than one store simultaneously (e.g. SET
    // foo bar followed by LPUSH foo x both succeed today). That's a known,
    // deliberately out-of-scope gap (see project notes), not something this
    // helper fixes. What this helper does is give DEL/EXISTS/EXPIRE/TTL/TYPE
    // deterministic behavior if that ever happens: fixed check order
    // string -> hash -> list -> zset, act on the first match only. In the
    // expected/normal case (a key belongs to exactly one store) this is
    // just a plain single-store lookup.
    enum class KeyType
    {
        None,
        String,
        Hash,
        List,
        Zset
    };

    KeyType find_key_type(const std::string &key)
    {
        if (g_string_store.exists(key))
            return KeyType::String;
        if (g_hash_store.exists(key))
            return KeyType::Hash;
        if (g_list_store.exists(key))
            return KeyType::List;
        if (g_zset_store.exists(key))
            return KeyType::Zset;
        return KeyType::None;
    }

    std::string to_upper(const std::string &s)
    {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(std::toupper(c)); });
        return out;
    }

    std::string to_lower(const std::string &s)
    {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(std::tolower(c)); });
        return out;
    }

    void send_simple(ClientConnection &conn, const std::string &s) { conn.write_buffer += encode_simple_string(s); }
    void send_error(ClientConnection &conn, const std::string &s) { conn.write_buffer += encode_error(s); }
    void send_integer(ClientConnection &conn, long long n) { conn.write_buffer += encode_integer(n); }
    void send_bulk(ClientConnection &conn, const std::string &s) { conn.write_buffer += encode_bulk_string(s); }
    void send_null_bulk(ClientConnection &conn) { conn.write_buffer += encode_null_bulk_string(); }
    // New: HGETALL is the first real consumer of encode_resp_array (was declared
    // since Phase 2/Session 3 but unused by any handler until now).
    void send_array(ClientConnection &conn, const std::vector<std::string> &items) { conn.write_buffer += encode_resp_array(items); }
    // New (Phase 4 list sub-phase): first real consumer of encode_null_array,
    // declared since Phase 2 alongside encode_resp_array but unused until
    // LPOP/RPOP with an explicit count needed to distinguish "key doesn't
    // exist" (nil array) from "key exists but count was 0" (empty array).
    void send_null_array(ClientConnection &conn) { conn.write_buffer += encode_null_array(); }

    void send_wrong_arity(ClientConnection &conn, const std::string &command_name)
    {
        send_error(conn, "ERR wrong number of arguments for '" + to_lower(command_name) + "' command");
    }

    bool parse_strict_ll(const std::string &s, long long &out)
    {
        if (s.empty())
        {
            return false;
        }
        auto result = std::from_chars(s.data(), s.data() + s.size(), out);
        return result.ec == std::errc() && result.ptr == s.data() + s.size();
    }

    // New (Phase 4 zset sub-phase): strict double parse for ZADD's score
    // arguments and ZINCRBY's increment argument. Same all-or-nothing
    // contract as parse_strict_ll -- the entire token must parse as a
    // float, no partial/trailing-garbage acceptance.
    bool parse_strict_double(const std::string &s, double &out)
    {
        if (s.empty())
        {
            return false;
        }
        auto result = std::from_chars(s.data(), s.data() + s.size(), out);
        return result.ec == std::errc() && result.ptr == s.data() + s.size();
    }

    // New (Phase 4 zset sub-phase): renders a score for ZSCORE/ZINCRBY/
    // ZRANGE WITHSCORES replies. Integer-valued doubles render without a
    // decimal point ("5", not "5.0"); everything else uses 17-digit
    // precision. NOT byte-identical to real Redis's internal
    // shortest-round-trip double formatter -- correct and round-trippable,
    // but a direct diff against real redis-cli output could show
    // differences in edge cases (e.g. very large magnitudes exceeding
    // long long range fall through to the ostringstream branch rather than
    // the integer-literal branch).
    std::string format_double(double d)
    {
        if (d == static_cast<double>(static_cast<long long>(d)))
        {
            return std::to_string(static_cast<long long>(d));
        }
        std::ostringstream oss;
        oss << std::setprecision(17) << d;
        return oss.str();
    }

    void aof_log_if_enabled(const std::vector<std::string> &args) { (void)args; }
    void propagate_to_followers(const std::vector<std::string> &args) { (void)args; }

    // --- Command handlers -------------------------------------------------

    void cmd_ping(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() == 1)
        {
            send_simple(conn, "PONG");
            return;
        }
        if (args.size() == 2)
        {
            send_bulk(conn, args[1]);
            return;
        }
        send_wrong_arity(conn, "ping");
    }

    void cmd_echo(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "echo");
            return;
        }
        send_bulk(conn, args[1]);
    }

    void cmd_set(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "set");
            return;
        }

        const std::string &key = args[1];
        const std::string &value = args[2];

        bool has_ex = false, has_px = false, has_nx = false, has_xx = false;
        long long ex_seconds = 0, px_millis = 0;

        for (size_t i = 3; i < args.size(); ++i)
        {
            std::string flag = to_upper(args[i]);
            if (flag == "EX" || flag == "PX")
            {
                if (has_ex || has_px)
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                if (i + 1 >= args.size())
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                long long parsed = 0;
                if (!parse_strict_ll(args[i + 1], parsed) || parsed <= 0)
                {
                    send_error(conn, "ERR value is not an integer or out of range");
                    return;
                }
                if (flag == "EX")
                {
                    has_ex = true;
                    ex_seconds = parsed;
                }
                else
                {
                    has_px = true;
                    px_millis = parsed;
                }
                ++i;
            }
            else if (flag == "NX")
            {
                if (has_xx)
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                has_nx = true;
            }
            else if (flag == "XX")
            {
                if (has_nx)
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                has_xx = true;
            }
            else
            {
                send_error(conn, "ERR syntax error");
                return;
            }
        }

        bool key_exists = g_string_store.exists(key);
        if ((has_nx && key_exists) || (has_xx && !key_exists))
        {
            send_null_bulk(conn);
            return;
        }

        std::optional<std::chrono::steady_clock::time_point> expires_at = std::nullopt;
        if (has_ex)
        {
            expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(ex_seconds);
        }
        else if (has_px)
        {
            expires_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(px_millis);
        }

        g_string_store.set(key, value, expires_at);
        send_simple(conn, "OK");
    }

    void cmd_get(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "get");
            return;
        }
        std::string value;
        if (g_string_store.get(args[1], value))
        {
            send_bulk(conn, value);
        }
        else
        {
            send_null_bulk(conn);
        }
    }

    void cmd_del(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 2)
        {
            send_wrong_arity(conn, "del");
            return;
        }
        long long count = 0;
        for (size_t i = 1; i < args.size(); ++i)
        {
            const std::string &key = args[i];
            switch (find_key_type(key))
            {
            case KeyType::String:
                if (g_string_store.del(key))
                    ++count;
                break;
            case KeyType::Hash:
                if (g_hash_store.del(key))
                    ++count;
                break;
            case KeyType::List:
                if (g_list_store.del(key))
                    ++count;
                break;
            case KeyType::Zset:
                if (g_zset_store.del(key))
                    ++count;
                break;
            case KeyType::None:
                break;
            }
        }
        send_integer(conn, count);
    }

    void cmd_exists(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 2)
        {
            send_wrong_arity(conn, "exists");
            return;
        }
        long long count = 0;
        for (size_t i = 1; i < args.size(); ++i)
        {
            if (find_key_type(args[i]) != KeyType::None)
            {
                ++count;
            }
        }
        send_integer(conn, count);
    }

    void cmd_expire(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "expire");
            return;
        }
        long long seconds = 0;
        if (!parse_strict_ll(args[2], seconds))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }
        const std::string &key = args[1];
        bool ok = false;
        switch (find_key_type(key))
        {
        case KeyType::String:
            ok = g_string_store.expire(key, seconds);
            break;
        case KeyType::Hash:
            ok = g_hash_store.expire(key, seconds);
            break;
        case KeyType::List:
            ok = g_list_store.expire(key, seconds);
            break;
        case KeyType::Zset:
            ok = g_zset_store.expire(key, seconds);
            break;
        case KeyType::None:
            ok = false;
            break;
        }
        send_integer(conn, ok ? 1 : 0);
    }

    void cmd_ttl(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "ttl");
            return;
        }
        const std::string &key = args[1];
        long long result = -2;
        switch (find_key_type(key))
        {
        case KeyType::String:
            result = g_string_store.ttl(key);
            break;
        case KeyType::Hash:
            result = g_hash_store.ttl(key);
            break;
        case KeyType::List:
            result = g_list_store.ttl(key);
            break;
        case KeyType::Zset:
            result = g_zset_store.ttl(key);
            break;
        case KeyType::None:
            result = -2;
            break;
        }
        send_integer(conn, result);
    }

    void cmd_incr(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "incr");
            return;
        }
        long long result = 0;
        std::string error;
        if (!g_string_store.incr_by(args[1], 1, result, error))
        {
            send_error(conn, error);
            return;
        }
        send_integer(conn, result);
    }

    void cmd_decr(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "decr");
            return;
        }
        long long result = 0;
        std::string error;
        if (!g_string_store.incr_by(args[1], -1, result, error))
        {
            send_error(conn, error);
            return;
        }
        send_integer(conn, result);
    }

    void cmd_append(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "append");
            return;
        }
        send_integer(conn, static_cast<long long>(g_string_store.append(args[1], args[2])));
    }

    void cmd_strlen(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "strlen");
            return;
        }
        send_integer(conn, static_cast<long long>(g_string_store.strlen_of(args[1])));
    }

    // --- Phase 4: hash command handlers ------------------------------------

    // HSET key field value [field value ...]
    // Real Redis (4.0+) accepts multiple field/value pairs per call and
    // replies with the count of *new* fields added (overwrites of existing
    // fields don't count). Supported here even though the plan's Phase 4
    // line only lists "HSET" without specifying arity, because (a) it's a
    // trivial extension of the single-field case -- the loop below just
    // calls HashStore::hset once per pair -- and (b) the project's own
    // stated goal is testability against real redis-cli, which will send
    // multi-field HSET calls.
    void cmd_hset(ClientConnection &conn, const std::vector<std::string> &args)
    {
        // args[0]=HSET, args[1]=key, then field/value pairs from args[2] on.
        // Need at least one pair, and the trailing tokens must form complete
        // pairs (even count).
        if (args.size() < 4 || (args.size() - 2) % 2 != 0)
        {
            send_wrong_arity(conn, "hset");
            return;
        }

        const std::string &key = args[1];
        long long new_fields = 0;
        for (size_t i = 2; i < args.size(); i += 2)
        {
            if (g_hash_store.hset(key, args[i], args[i + 1]))
            {
                ++new_fields;
            }
        }
        send_integer(conn, new_fields);
    }

    void cmd_hget(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "hget");
            return;
        }
        std::string value;
        if (g_hash_store.hget(args[1], args[2], value))
        {
            send_bulk(conn, value);
        }
        else
        {
            send_null_bulk(conn);
        }
    }

    // HDEL key field [field ...]
    void cmd_hdel(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "hdel");
            return;
        }
        std::vector<std::string> fields(args.begin() + 2, args.end());
        send_integer(conn, static_cast<long long>(g_hash_store.hdel(args[1], fields)));
    }

    void cmd_hgetall(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "hgetall");
            return;
        }
        send_array(conn, g_hash_store.hgetall(args[1]));
    }

    void cmd_hexists(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "hexists");
            return;
        }
        send_integer(conn, g_hash_store.hexists(args[1], args[2]) ? 1 : 0);
    }

    // --- Phase 4: list command handlers ------------------------------------

    // LPUSH key value [value ...]
    // Multi-value push supported per real Redis (each value pushed in
    // sequence, so the last value given ends up as the new head) --
    // same trivial-extension rationale as multi-field HSET above.
    void cmd_lpush(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "lpush");
            return;
        }
        std::vector<std::string> values(args.begin() + 2, args.end());
        send_integer(conn, g_list_store.lpush(args[1], values));
    }

    // RPUSH key value [value ...]
    void cmd_rpush(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "rpush");
            return;
        }
        std::vector<std::string> values(args.begin() + 2, args.end());
        send_integer(conn, g_list_store.rpush(args[1], values));
    }

    // LPOP key [count]
    // Decision (logged per project discipline, not silently assumed):
    // no-count form replies with a bulk string (or null bulk if missing/
    // empty); count form always replies with an array, using a *null*
    // array specifically when the key doesn't exist (matches real Redis
    // LPOP/RPOP's documented nil-on-missing-key behavior for both forms,
    // as distinct from HGETALL's empty-array-on-missing-key convention --
    // different commands, different documented reply shapes, not an
    // inconsistency). A count of 0 on an existing key yields an empty
    // array, list untouched. Negative count is a syntax/range error.
    void cmd_lpop(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() == 2)
        {
            auto result = g_list_store.lpop(args[1], 1);
            if (!result.has_value() || result->empty())
            {
                send_null_bulk(conn);
            }
            else
            {
                send_bulk(conn, (*result)[0]);
            }
            return;
        }

        if (args.size() != 3)
        {
            send_wrong_arity(conn, "lpop");
            return;
        }

        long long count = 0;
        if (!parse_strict_ll(args[2], count))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }
        if (count < 0)
        {
            send_error(conn, "ERR value is out of range, must be positive");
            return;
        }

        auto result = g_list_store.lpop(args[1], count);
        if (!result.has_value())
        {
            send_null_array(conn);
        }
        else
        {
            send_array(conn, *result);
        }
    }

    // RPOP key [count] -- same decisions as LPOP, mirrored for the tail.
    void cmd_rpop(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() == 2)
        {
            auto result = g_list_store.rpop(args[1], 1);
            if (!result.has_value() || result->empty())
            {
                send_null_bulk(conn);
            }
            else
            {
                send_bulk(conn, (*result)[0]);
            }
            return;
        }

        if (args.size() != 3)
        {
            send_wrong_arity(conn, "rpop");
            return;
        }

        long long count = 0;
        if (!parse_strict_ll(args[2], count))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }
        if (count < 0)
        {
            send_error(conn, "ERR value is out of range, must be positive");
            return;
        }

        auto result = g_list_store.rpop(args[1], count);
        if (!result.has_value())
        {
            send_null_array(conn);
        }
        else
        {
            send_array(conn, *result);
        }
    }

    // LRANGE key start stop
    // Decision: Redis-style negative-index translation and clamping,
    // delegated entirely to ListStore::lrange (see list_store.h/.cpp for
    // the exact rule). Missing key -> empty array, not an error, matching
    // real Redis.
    void cmd_lrange(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 4)
        {
            send_wrong_arity(conn, "lrange");
            return;
        }
        long long start = 0, stop = 0;
        if (!parse_strict_ll(args[2], start) || !parse_strict_ll(args[3], stop))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }
        send_array(conn, g_list_store.lrange(args[1], start, stop));
    }

    void cmd_llen(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "llen");
            return;
        }
        send_integer(conn, g_list_store.llen(args[1]));
    }

    // --- Phase 4: zset command handlers -------------------------------------

    // ZADD key score member [score member ...]
    // Decision: only the base form -- no NX/XX/GT/LT/CH flags (out of scope
    // per the plan's one-line spec). Replies with the count of newly added
    // members, matching real Redis's default (unflagged) ZADD.
    void cmd_zadd(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 4 || (args.size() - 2) % 2 != 0)
        {
            send_wrong_arity(conn, "zadd");
            return;
        }
        std::vector<std::pair<double, std::string>> pairs;
        pairs.reserve((args.size() - 2) / 2);
        for (size_t i = 2; i < args.size(); i += 2)
        {
            double score = 0.0;
            if (!parse_strict_double(args[i], score))
            {
                send_error(conn, "ERR value is not a valid float");
                return;
            }
            pairs.emplace_back(score, args[i + 1]);
        }
        send_integer(conn, g_zset_store.zadd(args[1], pairs));
    }

    void cmd_zscore(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "zscore");
            return;
        }
        auto score = g_zset_store.zscore(args[1], args[2]);
        if (!score.has_value())
        {
            send_null_bulk(conn);
            return;
        }
        send_bulk(conn, format_double(*score));
    }

    // ZRANK key member -- 0-based ascending rank. Missing key or member ->
    // null bulk (matches real Redis's nil reply for ZRANK on a nonexistent
    // element), not an error.
    void cmd_zrank(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "zrank");
            return;
        }
        auto rank = g_zset_store.zrank(args[1], args[2]);
        if (!rank.has_value())
        {
            send_null_bulk(conn);
            return;
        }
        send_integer(conn, *rank);
    }

    // ZINCRBY key increment member -- creates key/member with score ==
    // increment if either doesn't exist yet, matching real Redis. Always
    // replies with the new score as a bulk string.
    void cmd_zincrby(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 4)
        {
            send_wrong_arity(conn, "zincrby");
            return;
        }
        double increment = 0.0;
        if (!parse_strict_double(args[2], increment))
        {
            send_error(conn, "ERR value is not a valid float");
            return;
        }
        double new_score = g_zset_store.zincrby(args[1], increment, args[3]);
        send_bulk(conn, format_double(new_score));
    }

    // ZRANGE key start stop [WITHSCORES]
    // Decision, not specified by the plan's one-line ZRANGE spec: optional
    // trailing WITHSCORES flag (matches real Redis), added because a sorted
    // set with no way to read scores back via ZRANGE would be hard to
    // verify against real redis-cli. Without WITHSCORES: plain member list
    // in ascending-rank order (mirrors LRANGE). With WITHSCORES: interleaved
    // member,score,member,score,... using format_double for each score.
    // Index translation/clamping is delegated entirely to
    // ZsetStore::zrange, same convention as LRANGE. Missing key -> empty
    // array, not an error.
    void cmd_zrange(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 4 && args.size() != 5)
        {
            send_wrong_arity(conn, "zrange");
            return;
        }
        bool with_scores = false;
        if (args.size() == 5)
        {
            if (to_upper(args[4]) != "WITHSCORES")
            {
                send_error(conn, "ERR syntax error");
                return;
            }
            with_scores = true;
        }
        long long start = 0, stop = 0;
        if (!parse_strict_ll(args[2], start) || !parse_strict_ll(args[3], stop))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }

        auto result = g_zset_store.zrange(args[1], start, stop);
        std::vector<std::string> reply;
        reply.reserve(with_scores ? result.size() * 2 : result.size());
        for (const auto &entry : result)
        {
            reply.push_back(entry.first);
            if (with_scores)
            {
                reply.push_back(format_double(entry.second));
            }
        }
        send_array(conn, reply);
    }

    // ZREM key member [member ...]
    // Removes the given members from the sorted set. Replies with the
    // count of members actually removed -- members not present are
    // silently skipped, not an error, matching real Redis. Missing key ->
    // 0, not an error. Mirrors HDEL's variadic-members arity shape
    // (args[1]=key, args[2..]=members, at least one member required).
    // Delegated entirely to ZsetStore::zrem, which also handles
    // empty-key erasure as a direct consequence of removal existing.
    void cmd_zrem(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "zrem");
            return;
        }
        std::vector<std::string> members(args.begin() + 2, args.end());
        send_integer(conn, g_zset_store.zrem(args[1], members));
    }

    // TYPE key
    // New command: reports which store currently holds the key, as a
    // simple string (matches real Redis's TYPE reply format -- +string,
    // +hash, +list, +zset, +none -- not a bulk string). Read-only.
    void cmd_type(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "type");
            return;
        }
        switch (find_key_type(args[1]))
        {
        case KeyType::String:
            send_simple(conn, "string");
            break;
        case KeyType::Hash:
            send_simple(conn, "hash");
            break;
        case KeyType::List:
            send_simple(conn, "list");
            break;
        case KeyType::Zset:
            send_simple(conn, "zset");
            break;
        case KeyType::None:
            send_simple(conn, "none");
            break;
        }
    }

    const std::unordered_map<std::string, CommandSpec> &command_table()
    {
        static const std::unordered_map<std::string, CommandSpec> table = {
            {"PING", {cmd_ping, false}},
            {"ECHO", {cmd_echo, false}},
            {"SET", {cmd_set, true}},
            {"GET", {cmd_get, false}},
            {"DEL", {cmd_del, true}},
            {"EXISTS", {cmd_exists, false}},
            {"EXPIRE", {cmd_expire, true}},
            {"TTL", {cmd_ttl, false}},
            {"TYPE", {cmd_type, false}},
            {"INCR", {cmd_incr, true}},
            {"DECR", {cmd_decr, true}},
            {"APPEND", {cmd_append, true}},
            {"STRLEN", {cmd_strlen, false}},
            {"HSET", {cmd_hset, true}},
            {"HGET", {cmd_hget, false}},
            {"HDEL", {cmd_hdel, true}},
            {"HGETALL", {cmd_hgetall, false}},
            {"HEXISTS", {cmd_hexists, false}},
            {"LPUSH", {cmd_lpush, true}},
            {"RPUSH", {cmd_rpush, true}},
            {"LPOP", {cmd_lpop, true}},
            {"RPOP", {cmd_rpop, true}},
            {"LRANGE", {cmd_lrange, false}},
            {"LLEN", {cmd_llen, false}},
            {"ZADD", {cmd_zadd, true}},
            {"ZSCORE", {cmd_zscore, false}},
            {"ZRANK", {cmd_zrank, false}},
            {"ZINCRBY", {cmd_zincrby, true}},
            {"ZRANGE", {cmd_zrange, false}},
            {"ZREM", {cmd_zrem, true}},
        };
        return table;
    }

} // namespace

void execute_command(ClientConnection &conn, const std::vector<std::string> &args)
{
    if (args.empty())
    {
        send_error(conn, "ERR unknown command");
        return;
    }

    std::string name = to_upper(args[0]);
    const auto &table = command_table();
    auto it = table.find(name);
    if (it == table.end())
    {
        send_error(conn, "ERR unknown command '" + args[0] + "'");
        return;
    }

    it->second.handler(conn, args);

    if (it->second.is_write)
    {
        aof_log_if_enabled(args);
        propagate_to_followers(args);
    }
}