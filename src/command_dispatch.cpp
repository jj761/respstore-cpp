#include "command_dispatch.h"
#include "aof.h"
#include "persistence.h"
#include "replication.h"
#include "rdb.h"
#include "server.h"
#include "util/strconv.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <malloc.h>
#include <optional>
#include <string_view>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>

// ---------------------------------------------------------------------------
// The four datastore instances (declared extern in command_dispatch.h).
// ---------------------------------------------------------------------------
StringStore g_string_store;
HashStore g_hash_store;
ListStore g_list_store;
ZsetStore g_zset_store;

// Wall clock (system_clock), not steady_clock: this is the clock for
// absolute deadlines that must mean the same instant after a restart or on
// another machine. In-memory deadlines use steady_clock (see expiry.h).
long long wall_clock_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

namespace
{
    WriteObserver g_write_observer;

    // Cross-type keyspace lookup for DEL/EXISTS/EXPIRE/TTL/TYPE and friends.
    //
    // Invariant: a key lives in at most one of the four stores. Every
    // type-specific command checks the key's type first and replies
    // WRONGTYPE on a mismatch, and SET removes the key from the other stores
    // before writing, so the invariant holds by construction and the first
    // match below is the only match.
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

    // Removes `key` from whichever store holds it. True if something was removed.
    bool delete_key(const std::string &key)
    {
        switch (find_key_type(key))
        {
        case KeyType::String:
            return g_string_store.del(key);
        case KeyType::Hash:
            return g_hash_store.del(key);
        case KeyType::List:
            return g_list_store.del(key);
        case KeyType::Zset:
            return g_zset_store.del(key);
        case KeyType::None:
            break;
        }
        return false;
    }

    const char *const kWrongType = "WRONGTYPE Operation against a key holding the wrong kind of value";

    // True (and the WRONGTYPE error sent) if `key` exists with a type other
    // than `want`. A missing key is fine: the command will create it or
    // treat it as empty.
    bool reject_wrong_type(ClientConnection &conn, const std::string &key, KeyType want);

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
    void send_bulk(ClientConnection &conn, const std::string &s) { append_bulk_string(conn.write_buffer, s); }
    void send_null_bulk(ClientConnection &conn) { conn.write_buffer += encode_null_bulk_string(); }
    void send_array(ClientConnection &conn, const std::vector<std::string> &items) { append_resp_array(conn.write_buffer, items); }
    void send_null_array(ClientConnection &conn) { conn.write_buffer += encode_null_array(); }

    void send_wrong_arity(ClientConnection &conn, const std::string &command_name)
    {
        send_error(conn, "ERR wrong number of arguments for '" + to_lower(command_name) + "' command");
    }

    bool reject_wrong_type(ClientConnection &conn, const std::string &key, KeyType want)
    {
        KeyType have = find_key_type(key);
        if (have == KeyType::None || have == want)
            return false;
        send_error(conn, kWrongType);
        return true;
    }

    const char *const kNotInteger = "ERR value is not an integer or out of range";
    const char *const kNotFloat = "ERR value is not a valid float";

    bool parse_strict_ll(const std::string &s, long long &out)
    {
        return parse_redis_int(s, out);
    }

    // Parses a score or increment. Accepts what Redis accepts (an optional
    // leading '+', "inf"/"+inf"/"-inf") and rejects NaN in every spelling:
    // a NaN score corrupts the skiplist order (F3).
    bool parse_score(const std::string &s, double &out)
    {
        std::string_view v(s);
        if (!v.empty() && v[0] == '+')
        {
            v.remove_prefix(1);
            if (!v.empty() && (v[0] == '+' || v[0] == '-'))
                return false;
        }
        if (v.empty())
            return false;
        auto result = std::from_chars(v.data(), v.data() + v.size(), out);
        if (result.ec != std::errc() || result.ptr != v.data() + v.size())
            return false;
        return !std::isnan(out);
    }

    // Shortest representation that parses back to the same double, which is
    // what Redis 7 prints (0.1 -> "0.1", not "0.10000000000000001"). Also
    // removes the old double -> long long cast, which was undefined for
    // values outside the long long range (F14).
    std::string format_double(double d)
    {
        if (std::isinf(d))
            return d > 0 ? "inf" : "-inf";
        char buf[64];
        auto result = std::to_chars(buf, buf + sizeof(buf), d);
        return std::string(buf, result.ptr);
    }

    bool checked_mul(long long a, long long b, long long &out) { return !__builtin_mul_overflow(a, b, &out); }
    bool checked_add(long long a, long long b, long long &out) { return !__builtin_add_overflow(a, b, &out); }

    std::string invalid_expire(const std::string &command)
    {
        return "ERR invalid expire time in '" + to_lower(command) + "' command";
    }

    // Applies an absolute wall-clock deadline to `key` (any type). A
    // deadline already in the past deletes the key, as in Redis. Returns
    // false if the key does not exist. Records the canonical form.
    bool apply_deadline(const std::string &key, long long abs_ms, CommandContext &ctx)
    {
        KeyType type = find_key_type(key);
        if (type == KeyType::None)
            return false;
        long long remaining = 0;
        if (!checked_add(abs_ms, -wall_clock_now_ms(), remaining) || remaining <= 0)
        {
            delete_key(key);
            ctx.log({"DEL", key});
            return true;
        }
        switch (type)
        {
        case KeyType::String:
            g_string_store.pexpire(key, remaining);
            break;
        case KeyType::Hash:
            g_hash_store.pexpire(key, remaining);
            break;
        case KeyType::List:
            g_list_store.pexpire(key, remaining);
            break;
        case KeyType::Zset:
            g_zset_store.pexpire(key, remaining);
            break;
        case KeyType::None:
            break;
        }
        ctx.log({"PEXPIREAT", key, std::to_string(abs_ms)});
        return true;
    }

    // --- Command handlers -------------------------------------------------

    void cmd_ping(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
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

    void cmd_echo(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "echo");
            return;
        }
        send_bulk(conn, args[1]);
    }

    // SET key value [NX | XX] [EX s | PX ms | EXAT unix-s | PXAT unix-ms | KEEPTTL]
    //
    // Logged as ONE canonical record: "SET key value PXAT <abs-ms>" when it
    // carries an expiry, "SET key value KEEPTTL" or plain "SET key value"
    // otherwise. NX/XX are dropped (they were already evaluated). The old
    // code wrote SET and then a separate PEXPIREAT, two fsyncs and a crash
    // window in which the key came back without its TTL (F9).
    void cmd_set(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "set");
            return;
        }

        const std::string &key = args[1];
        const std::string &value = args[2];

        bool has_nx = false, has_xx = false, keep_ttl = false;
        std::optional<long long> abs_ms; // absolute wall-clock deadline

        for (size_t i = 3; i < args.size(); ++i)
        {
            std::string flag = to_upper(args[i]);
            if (flag == "EX" || flag == "PX" || flag == "EXAT" || flag == "PXAT")
            {
                if (abs_ms.has_value() || keep_ttl || i + 1 >= args.size())
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                long long n = 0;
                if (!parse_strict_ll(args[i + 1], n))
                {
                    send_error(conn, kNotInteger);
                    return;
                }
                bool seconds = flag == "EX" || flag == "EXAT";
                bool relative = flag == "EX" || flag == "PX";
                long long ms = 0, abs = 0;
                if (n <= 0 || (seconds && !checked_mul(n, 1000, ms)) ||
                    (relative && !checked_add(wall_clock_now_ms(), seconds ? ms : n, abs)))
                {
                    send_error(conn, invalid_expire("set"));
                    return;
                }
                if (!relative)
                    abs = seconds ? ms : n;
                abs_ms = abs;
                ++i;
            }
            else if (flag == "KEEPTTL")
            {
                if (abs_ms.has_value())
                {
                    send_error(conn, "ERR syntax error");
                    return;
                }
                keep_ttl = true;
            }
            else if (flag == "NX" && !has_xx)
            {
                has_nx = true;
            }
            else if (flag == "XX" && !has_nx)
            {
                has_xx = true;
            }
            else
            {
                send_error(conn, "ERR syntax error");
                return;
            }
        }

        KeyType existing = find_key_type(key);
        bool key_exists = existing != KeyType::None;
        if ((has_nx && key_exists) || (has_xx && !key_exists))
        {
            send_null_bulk(conn);
            return;
        }
        if (key_exists && existing != KeyType::String)
        {
            // SET overwrites a key of any type, like Redis: drop the old
            // value so the key never lives in two stores at once.
            delete_key(key);
        }

        if (keep_ttl)
        {
            g_string_store.set_keep_ttl(key, value);
            ctx.log({"SET", key, value, "KEEPTTL"});
        }
        else if (abs_ms.has_value())
        {
            g_string_store.set(key, value, expiry::deadline_after_ms(*abs_ms - wall_clock_now_ms()));
            ctx.log({"SET", key, value, "PXAT", std::to_string(*abs_ms)});
        }
        else
        {
            g_string_store.set(key, value);
            ctx.log({"SET", key, value});
        }
        send_simple(conn, "OK");
    }

    void cmd_get(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "get");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::String))
            return;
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

    // DEL logs only the keys it actually removed (nothing if none).
    void cmd_del(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 2)
        {
            send_wrong_arity(conn, "del");
            return;
        }
        std::vector<std::string> removed = {"DEL"};
        for (size_t i = 1; i < args.size(); ++i)
        {
            if (delete_key(args[i]))
                removed.push_back(args[i]);
        }
        if (removed.size() > 1)
            ctx.log(removed);
        send_integer(conn, static_cast<long long>(removed.size() - 1));
    }

    void cmd_exists(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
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

    // EXPIRE / PEXPIRE / EXPIREAT / PEXPIREAT all reduce to one absolute
    // wall-clock deadline in milliseconds, checked for overflow (F4), then
    // apply_deadline(). Exact to the millisecond (F5): the old PEXPIREAT
    // floored to whole seconds, so a deadline under 1 s away expired at once.
    void expire_generic(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx,
                        long long unit_ms, bool relative)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, args[0]);
            return;
        }
        long long n = 0;
        if (!parse_strict_ll(args[2], n))
        {
            send_error(conn, kNotInteger);
            return;
        }
        long long ms = 0, abs = 0;
        if (!checked_mul(n, unit_ms, ms) || (relative && !checked_add(wall_clock_now_ms(), ms, abs)))
        {
            send_error(conn, invalid_expire(args[0]));
            return;
        }
        if (!relative)
            abs = ms;
        send_integer(conn, apply_deadline(args[1], abs, ctx) ? 1 : 0);
    }

    void cmd_expire(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        expire_generic(conn, args, ctx, 1000, true);
    }

    void cmd_pexpire(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        expire_generic(conn, args, ctx, 1, true);
    }

    void cmd_expireat(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        expire_generic(conn, args, ctx, 1000, false);
    }

    void cmd_pexpireat(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        expire_generic(conn, args, ctx, 1, false);
    }

    long long ttl_generic(const std::string &key, bool millis)
    {
        switch (find_key_type(key))
        {
        case KeyType::String:
            return millis ? g_string_store.pttl(key) : g_string_store.ttl(key);
        case KeyType::Hash:
            return millis ? g_hash_store.pttl(key) : g_hash_store.ttl(key);
        case KeyType::List:
            return millis ? g_list_store.pttl(key) : g_list_store.ttl(key);
        case KeyType::Zset:
            return millis ? g_zset_store.pttl(key) : g_zset_store.ttl(key);
        case KeyType::None:
            break;
        }
        return -2;
    }

    void cmd_ttl(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "ttl");
            return;
        }
        send_integer(conn, ttl_generic(args[1], false));
    }

    void cmd_pttl(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "pttl");
            return;
        }
        send_integer(conn, ttl_generic(args[1], true));
    }

    void cmd_persist(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "persist");
            return;
        }
        const std::string &key = args[1];
        bool ok = false;
        switch (find_key_type(key))
        {
        case KeyType::String:
            ok = g_string_store.persist(key);
            break;
        case KeyType::Hash:
            ok = g_hash_store.persist(key);
            break;
        case KeyType::List:
            ok = g_list_store.persist(key);
            break;
        case KeyType::Zset:
            ok = g_zset_store.persist(key);
            break;
        case KeyType::None:
            break;
        }
        if (ok)
            ctx.dirty();
        send_integer(conn, ok ? 1 : 0);
    }

    void incr_generic(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx,
                      long long delta)
    {
        if (reject_wrong_type(conn, args[1], KeyType::String))
            return;
        long long result = 0;
        std::string error;
        if (!g_string_store.incr_by(args[1], delta, result, error))
        {
            send_error(conn, error);
            return;
        }
        ctx.dirty();
        send_integer(conn, result);
    }

    void cmd_incr(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "incr");
            return;
        }
        incr_generic(conn, args, ctx, 1);
    }

    void cmd_decr(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "decr");
            return;
        }
        incr_generic(conn, args, ctx, -1);
    }

    void cmd_append(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "append");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::String))
            return;
        ctx.dirty();
        send_integer(conn, static_cast<long long>(g_string_store.append(args[1], args[2])));
    }

    void cmd_strlen(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "strlen");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::String))
            return;
        send_integer(conn, static_cast<long long>(g_string_store.strlen_of(args[1])));
    }

    // --- Hash commands ----------------------------------------------------------

    void cmd_hset(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 4 || (args.size() - 2) % 2 != 0)
        {
            send_wrong_arity(conn, "hset");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;

        const std::string &key = args[1];
        long long new_fields = 0;
        for (size_t i = 2; i < args.size(); i += 2)
        {
            if (g_hash_store.hset(key, args[i], args[i + 1]))
            {
                ++new_fields;
            }
        }
        ctx.dirty();
        send_integer(conn, new_fields);
    }

    void cmd_hget(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "hget");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;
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

    void cmd_hdel(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "hdel");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;
        std::vector<std::string> fields(args.begin() + 2, args.end());
        size_t removed = g_hash_store.hdel(args[1], fields);
        if (removed > 0)
            ctx.dirty();
        send_integer(conn, static_cast<long long>(removed));
    }

    void cmd_hgetall(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "hgetall");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;
        send_array(conn, g_hash_store.hgetall(args[1]));
    }

    void cmd_hexists(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "hexists");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;
        send_integer(conn, g_hash_store.hexists(args[1], args[2]) ? 1 : 0);
    }

    // --- List commands ----------------------------------------------------------

    void cmd_lpush(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "lpush");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::List))
            return;
        std::vector<std::string> values(args.begin() + 2, args.end());
        ctx.dirty();
        send_integer(conn, g_list_store.lpush(args[1], values));
    }

    void cmd_rpush(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "rpush");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::List))
            return;
        std::vector<std::string> values(args.begin() + 2, args.end());
        ctx.dirty();
        send_integer(conn, g_list_store.rpush(args[1], values));
    }

    // LPOP/RPOP key [count]. Logged only if something was popped, with the
    // count actually popped.
    void pop_generic(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx, bool left)
    {
        const char *name = left ? "lpop" : "rpop";
        if (args.size() != 2 && args.size() != 3)
        {
            send_wrong_arity(conn, name);
            return;
        }
        long long count = 1;
        if (args.size() == 3)
        {
            if (!parse_strict_ll(args[2], count))
            {
                send_error(conn, kNotInteger);
                return;
            }
            if (count < 0)
            {
                send_error(conn, "ERR value is out of range, must be positive");
                return;
            }
        }
        if (reject_wrong_type(conn, args[1], KeyType::List))
            return;
        auto result = left ? g_list_store.lpop(args[1], count) : g_list_store.rpop(args[1], count);
        if (result.has_value() && !result->empty())
        {
            if (args.size() == 2)
                ctx.dirty();
            else
                ctx.log({left ? "LPOP" : "RPOP", args[1], std::to_string(result->size())});
        }
        if (args.size() == 2)
        {
            if (!result.has_value() || result->empty())
                send_null_bulk(conn);
            else
                send_bulk(conn, (*result)[0]);
        }
        else if (!result.has_value())
        {
            send_null_array(conn);
        }
        else
        {
            send_array(conn, *result);
        }
    }

    void cmd_lpop(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        pop_generic(conn, args, ctx, true);
    }

    void cmd_rpop(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        pop_generic(conn, args, ctx, false);
    }

    void cmd_lrange(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 4)
        {
            send_wrong_arity(conn, "lrange");
            return;
        }
        long long start = 0, stop = 0;
        if (!parse_strict_ll(args[2], start) || !parse_strict_ll(args[3], stop))
        {
            send_error(conn, kNotInteger);
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::List))
            return;
        send_array(conn, g_list_store.lrange(args[1], start, stop));
    }

    void cmd_llen(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "llen");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::List))
            return;
        send_integer(conn, g_list_store.llen(args[1]));
    }

    // --- Sorted set commands --------------------------------------------------------

    void cmd_zadd(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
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
            if (!parse_score(args[i], score))
            {
                send_error(conn, kNotFloat);
                return;
            }
            pairs.emplace_back(score, args[i + 1]);
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        long long changed = 0;
        long long added = g_zset_store.zadd(args[1], pairs, &changed);
        if (changed > 0)
            ctx.dirty();
        send_integer(conn, added);
    }

    void cmd_zscore(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "zscore");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        auto score = g_zset_store.zscore(args[1], args[2]);
        if (!score.has_value())
        {
            send_null_bulk(conn);
            return;
        }
        send_bulk(conn, format_double(*score));
    }

    void cmd_zrank(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "zrank");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        auto rank = g_zset_store.zrank(args[1], args[2]);
        if (!rank.has_value())
        {
            send_null_bulk(conn);
            return;
        }
        send_integer(conn, *rank);
    }

    void cmd_zincrby(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 4)
        {
            send_wrong_arity(conn, "zincrby");
            return;
        }
        double increment = 0.0;
        if (!parse_score(args[2], increment))
        {
            send_error(conn, kNotFloat);
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        auto new_score = g_zset_store.zincrby(args[1], increment, args[3]);
        if (!new_score.has_value())
        {
            send_error(conn, "ERR resulting score is not a number (NaN)");
            return;
        }
        ctx.dirty();
        send_bulk(conn, format_double(*new_score));
    }

    void cmd_zrange(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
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
            send_error(conn, kNotInteger);
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;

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

    void cmd_zrem(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3)
        {
            send_wrong_arity(conn, "zrem");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        std::vector<std::string> members(args.begin() + 2, args.end());
        long long removed = g_zset_store.zrem(args[1], members);
        if (removed > 0)
            ctx.dirty();
        send_integer(conn, removed);
    }

    // TYPE key
    void cmd_type(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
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


    // --- Commands for redis-cli / redis-benchmark compatibility -------------

    const std::unordered_map<std::string, CommandSpec> &command_table();

    long long g_commands_processed = 0;

    // Glob matching with Redis's rules (stringmatchlen): * ? [abc] [^a] [a-z]
    // and \ to escape. Iterative with single-star backtracking, so a hostile
    // pattern cannot make it exponential.
    bool glob_match(const std::string &pat, const std::string &str, bool nocase = false)
    {
        auto lower = [nocase](char c)
        { return nocase ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : c; };
        size_t p = 0, s = 0;
        size_t star_p = std::string::npos, star_s = 0;
        while (s < str.size())
        {
            bool matched = false;
            size_t next_p = p;
            if (p < pat.size())
            {
                char pc = pat[p];
                if (pc == '*')
                {
                    star_p = p++;
                    star_s = s;
                    continue;
                }
                if (pc == '?')
                {
                    matched = true;
                    next_p = p + 1;
                }
                else if (pc == '[')
                {
                    size_t q = p + 1;
                    bool negate = q < pat.size() && pat[q] == '^';
                    if (negate)
                        ++q;
                    bool hit = false;
                    while (q < pat.size() && pat[q] != ']')
                    {
                        if (pat[q] == '\\' && q + 1 < pat.size())
                        {
                            hit = hit || lower(pat[q + 1]) == lower(str[s]);
                            q += 2;
                        }
                        else if (q + 2 < pat.size() && pat[q + 1] == '-' && pat[q + 2] != ']')
                        {
                            char lo = lower(pat[q]), hi = lower(pat[q + 2]);
                            if (lo > hi)
                                std::swap(lo, hi);
                            char c = lower(str[s]);
                            hit = hit || (c >= lo && c <= hi);
                            q += 3;
                        }
                        else
                        {
                            hit = hit || lower(pat[q]) == lower(str[s]);
                            ++q;
                        }
                    }
                    matched = negate ? !hit : hit;
                    next_p = q < pat.size() ? q + 1 : q; // past ']'
                }
                else if (pc == '\\' && p + 1 < pat.size())
                {
                    matched = lower(pat[p + 1]) == lower(str[s]);
                    next_p = p + 2;
                }
                else
                {
                    matched = lower(pc) == lower(str[s]);
                    next_p = p + 1;
                }
            }
            if (matched)
            {
                p = next_p;
                ++s;
                continue;
            }
            if (star_p == std::string::npos)
                return false;
            p = star_p + 1; // let the last '*' absorb one more character
            s = ++star_s;
        }
        while (p < pat.size() && pat[p] == '*')
            ++p;
        return p == pat.size();
    }

    void cmd_incrby(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "incrby");
            return;
        }
        long long delta = 0;
        if (!parse_strict_ll(args[2], delta))
        {
            send_error(conn, kNotInteger);
            return;
        }
        incr_generic(conn, args, ctx, delta);
    }

    void cmd_decrby(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "decrby");
            return;
        }
        long long delta = 0;
        if (!parse_strict_ll(args[2], delta))
        {
            send_error(conn, kNotInteger);
            return;
        }
        if (delta == std::numeric_limits<long long>::min())
        {
            send_error(conn, "ERR decrement would overflow");
            return;
        }
        incr_generic(conn, args, ctx, -delta);
    }

    // MSET k v [k v ...]: like SET for each pair (overwrites any type,
    // clears any TTL). Logged as sent: replaying it gives the same result.
    void cmd_mset(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() < 3 || args.size() % 2 == 0)
        {
            send_wrong_arity(conn, "mset");
            return;
        }
        for (size_t i = 1; i + 1 < args.size(); i += 2)
        {
            if (find_key_type(args[i]) != KeyType::String)
                delete_key(args[i]);
            g_string_store.set(args[i], args[i + 1]);
        }
        ctx.dirty();
        send_simple(conn, "OK");
    }

    // MGET: nil for a missing key and for a key of another type (no
    // WRONGTYPE, as in Redis).
    void cmd_mget(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() < 2)
        {
            send_wrong_arity(conn, "mget");
            return;
        }
        conn.write_buffer += "*" + std::to_string(args.size() - 1) + "\r\n";
        std::string value;
        for (size_t i = 1; i < args.size(); ++i)
        {
            if (g_string_store.get(args[i], value))
                send_bulk(conn, value);
            else
                send_null_bulk(conn);
        }
    }

    void cmd_hlen(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "hlen");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Hash))
            return;
        send_integer(conn, g_hash_store.hlen(args[1]));
    }

    void cmd_zcard(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "zcard");
            return;
        }
        if (reject_wrong_type(conn, args[1], KeyType::Zset))
            return;
        send_integer(conn, g_zset_store.zcard(args[1]));
    }

    size_t keyspace_size()
    {
        return g_string_store.size() + g_hash_store.size() + g_list_store.size() + g_zset_store.size();
    }

    void cmd_dbsize(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "dbsize");
            return;
        }
        send_integer(conn, static_cast<long long>(keyspace_size()));
    }

    // FLUSHALL [ASYNC|SYNC]: both run synchronously here. Logged without
    // the option.
    void cmd_flushall(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &ctx)
    {
        if (args.size() > 2)
        {
            send_error(conn, "ERR syntax error");
            return;
        }
        if (args.size() == 2)
        {
            std::string opt = to_upper(args[1]);
            if (opt != "ASYNC" && opt != "SYNC")
            {
                send_error(conn, "ERR syntax error");
                return;
            }
        }
        g_string_store.clear();
        g_hash_store.clear();
        g_list_store.clear();
        g_zset_store.clear();
        ctx.log({"FLUSHALL"});
        send_simple(conn, "OK");
    }

    // KEYS pattern: a linear scan of the whole keyspace, like Redis. Fine
    // for debugging and small datasets; blocks the server on large ones.
    void cmd_keys(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "keys");
            return;
        }
        std::vector<std::string> all;
        g_string_store.collect_keys(all);
        g_hash_store.collect_keys(all);
        g_list_store.collect_keys(all);
        g_zset_store.collect_keys(all);
        std::vector<std::string> matched;
        bool match_all = args[1] == "*";
        for (auto &k : all)
            if (match_all || glob_match(args[1], k))
                matched.push_back(std::move(k));
        send_array(conn, matched);
    }

    // SELECT: there is a single keyspace, so only database 0 exists.
    void cmd_select(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "select");
            return;
        }
        long long db = 0;
        if (!parse_strict_ll(args[1], db))
        {
            send_error(conn, kNotInteger);
            return;
        }
        if (db != 0)
        {
            send_error(conn, "ERR DB index is out of range");
            return;
        }
        send_simple(conn, "OK");
    }

    // QUIT: reply, then close once the reply is sent; anything the client
    // pipelined after QUIT is ignored.
    void cmd_quit(ClientConnection &conn, const std::vector<std::string> &, CommandContext &)
    {
        send_simple(conn, "OK");
        conn.close_after_flush = true;
    }

    void append_command_entry(std::string &out, const std::string &name, const CommandSpec &spec)
    {
        out += "*6\r\n";
        out += encode_bulk_string(to_lower(name));
        out += encode_integer(spec.arity);
        out += spec.is_write ? "*1\r\n+write\r\n" : "*1\r\n+readonly\r\n";
        out += encode_integer(spec.first_key);
        out += encode_integer(spec.last_key);
        out += encode_integer(spec.key_step);
    }

    // COMMAND [COUNT | DOCS | INFO name...]: enough for redis-cli, which asks
    // for COMMAND DOCS at startup and falls back to its built-in help when
    // the list is empty.
    void cmd_command(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        const auto &table = command_table();
        if (args.size() == 1)
        {
            conn.write_buffer += "*" + std::to_string(table.size()) + "\r\n";
            for (const auto &kv : table)
                append_command_entry(conn.write_buffer, kv.first, kv.second);
            return;
        }
        std::string sub = to_upper(args[1]);
        if (sub == "COUNT" && args.size() == 2)
        {
            send_integer(conn, static_cast<long long>(table.size()));
            return;
        }
        if (sub == "DOCS")
        {
            conn.write_buffer += "*0\r\n";
            return;
        }
        if (sub == "INFO")
        {
            conn.write_buffer += "*" + std::to_string(args.size() - 2) + "\r\n";
            for (size_t i = 2; i < args.size(); ++i)
            {
                auto it = table.find(to_upper(args[i]));
                if (it == table.end())
                    conn.write_buffer += "*-1\r\n";
                else
                    append_command_entry(conn.write_buffer, it->first, it->second);
            }
            return;
        }
        send_error(conn, "ERR unknown subcommand '" + args[1] + "'. Try COMMAND HELP.");
    }

    std::string current_dir()
    {
        char buf[4096];
        return ::getcwd(buf, sizeof(buf)) != nullptr ? std::string(buf) : std::string();
    }

    // CONFIG GET pattern: read-only view of the settings that exist here.
    void cmd_config(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        std::string sub = to_upper(args[1]);
        if (sub == "GET")
        {
            if (args.size() != 3)
            {
                send_wrong_arity(conn, "config|get");
                return;
            }
            const char *policy = aof_fsync_policy() == AofFsyncPolicy::Always     ? "always"
                                 : aof_fsync_policy() == AofFsyncPolicy::EverySec ? "everysec"
                                                                                  : "no";
            std::vector<std::pair<std::string, std::string>> params = {
                {"appendfsync", policy},
                {"appendonly", "yes"},
                {"bind", g_server != nullptr ? g_server->bind_address() : "127.0.0.1"},
                {"databases", "1"},
                {"dir", current_dir()},
                {"maxclients", std::to_string(g_server != nullptr ? g_server->max_clients() : 10000)},
                {"maxmemory", "0"},
                {"port", std::to_string(g_server != nullptr ? g_server->port() : 0)},
                {"save", ""},
            };
            std::vector<std::string> out;
            for (const auto &p : params)
                if (glob_match(args[2], p.first, /*nocase=*/true))
                {
                    out.push_back(p.first);
                    out.push_back(p.second);
                }
            send_array(conn, out);
            return;
        }
        if (sub == "SET" || sub == "RESETSTAT" || sub == "REWRITE")
        {
            send_error(conn, "ERR CONFIG " + sub + " is not supported; settings are command-line flags");
            return;
        }
        send_error(conn, "ERR unknown subcommand '" + args[1] + "'. Try CONFIG HELP.");
    }

    // --- Persistence and introspection ------------------------------------------

    // SAVE -- synchronous snapshot. Blocks the event loop until the
    // snapshot is durable (BGSAVE exists precisely to avoid that). The
    // ordering that makes it crash-safe lives in persistence.cpp.
    void cmd_save(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "save");
            return;
        }
        std::string err;
        if (!persistence_save(err))
        {
            send_error(conn, err);
            return;
        }
        send_simple(conn, "OK");
    }

    // BGSAVE -- forks a child that writes the snapshot while the parent
    // keeps serving. Refused while another background save is running.
    void cmd_bgsave(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "bgsave");
            return;
        }
        std::string err;
        if (!persistence_bgsave_start(err))
        {
            send_error(conn, err);
            return;
        }
        send_simple(conn, "Background saving started");
    }

    // LASTSAVE -- unix time of the last successful SAVE/BGSAVE.
    void cmd_lastsave(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "lastsave");
            return;
        }
        send_integer(conn, persistence_info().last_save_time);
    }

    // INFO [section] -- "key:value" lines grouped under "# Section" headers,
    // the text format redis-cli and client libraries expect.
    void cmd_info(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() > 2)
        {
            send_wrong_arity(conn, "info");
            return;
        }
        std::string want = args.size() == 2 ? to_lower(args[1]) : "all";
        auto wanted = [&want](const char *section)
        {
            return want == "all" || want == "default" || want == "everything" || want == section;
        };
        std::string out;
        if (wanted("server"))
        {
            static const long long started = wall_clock_now_ms();
            out += "# Server\r\n";
            out += "respstore_version:" RESPSTORE_VERSION "\r\n";
            out += "process_id:" + std::to_string(getpid()) + "\r\n";
            if (g_server != nullptr)
                out += "tcp_port:" + std::to_string(g_server->port()) + "\r\n";
            out += "uptime_in_seconds:" + std::to_string((wall_clock_now_ms() - started) / 1000) + "\r\n";
            out += "\r\n";
        }
        if (wanted("clients"))
        {
            out += "# Clients\r\n";
            out += "connected_clients:" + std::to_string(g_server ? g_server->client_count() : 0) + "\r\n";
            out += "\r\n";
        }
        if (wanted("memory"))
        {
            struct mallinfo2 mi = mallinfo2();
            size_t used = mi.uordblks + mi.hblkhd; // heap in use + mmapped blocks
            char human[32];
            std::snprintf(human, sizeof(human), "%.2fM", static_cast<double>(used) / (1024.0 * 1024.0));
            out += "# Memory\r\n";
            out += "used_memory:" + std::to_string(used) + "\r\n";
            out += std::string("used_memory_human:") + human + "\r\n";
            out += "maxmemory:0\r\n";
            out += "\r\n";
        }
        if (wanted("persistence"))
        {
            PersistenceInfo p = persistence_info();
            out += "# Persistence\r\n";
            out += "loading:0\r\n";
            out += "rdb_changes_since_last_save:" + std::to_string(p.changes_since_last_save) + "\r\n";
            out += std::string("rdb_bgsave_in_progress:") + (p.bgsave_in_progress ? "1" : "0") + "\r\n";
            out += "rdb_last_save_time:" + std::to_string(p.last_save_time) + "\r\n";
            out += std::string("rdb_last_bgsave_status:") + (p.last_bgsave_ok ? "ok" : "err") + "\r\n";
            out += "rdb_covered_aof_seq:" + std::to_string(p.snapshot_covered_seq) + "\r\n";
            out += "aof_enabled:1\r\n";
            out += "aof_current_segment:" + std::to_string(p.aof_current_seq) + "\r\n";
            out += "aof_current_size:" + std::to_string(p.aof_current_size) + "\r\n";
            const char *policy = aof_fsync_policy() == AofFsyncPolicy::Always     ? "always"
                                 : aof_fsync_policy() == AofFsyncPolicy::EverySec ? "everysec"
                                                                                  : "no";
            out += std::string("aof_fsync:") + policy + "\r\n";
            out += "aof_fsyncs:" + std::to_string(aof_fsync_count()) + "\r\n";
            out += "\r\n";
        }
        if (wanted("stats"))
        {
            out += "# Stats\r\n";
            out += "total_connections_received:" + std::to_string(g_server ? g_server->total_connections() : 0) + "\r\n";
            out += "total_commands_processed:" + std::to_string(g_commands_processed) + "\r\n";
            out += "rejected_connections:" + std::to_string(g_server ? g_server->rejected_connections() : 0) + "\r\n";
            out += "expired_keys:" + std::to_string(expiry::expired_key_count()) + "\r\n";
            out += "\r\n";
        }
        if (wanted("replication"))
            out += replication_info_section();
        if (wanted("keyspace"))
        {
            out += "# Keyspace\r\n";
            size_t keys = keyspace_size();
            if (keys > 0)
            {
                size_t expires = g_string_store.count_with_ttl() + g_hash_store.count_with_ttl() +
                                 g_list_store.count_with_ttl() + g_zset_store.count_with_ttl();
                out += "db0:keys=" + std::to_string(keys) + ",expires=" + std::to_string(expires) +
                       ",avg_ttl=0\r\n";
            }
            out += "\r\n";
        }
        send_bulk(conn, out);
    }

    // --- Replication ----------------------------------------------------------

    // REPLICAOF host port | REPLICAOF NO ONE (SLAVEOF is the old name).
    void cmd_replicaof(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, to_lower(args[0]));
            return;
        }
        if (to_lower(args[1]) == "no" && to_lower(args[2]) == "one")
        {
            replication_promote();
            send_simple(conn, "OK");
            return;
        }
        if (conn.is_master_link)
        {
            send_error(conn, "ERR command not allowed on the master link");
            return;
        }
        long long port = 0;
        if (!parse_strict_ll(args[2], port) || port <= 0 || port > 65535)
        {
            send_error(conn, "ERR Invalid master port");
            return;
        }
        replication_set_master(args[1], static_cast<int>(port));
        send_simple(conn, "OK");
    }

    void cmd_psync(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        replication_handle_psync(conn, args);
    }

    void cmd_replconf(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        replication_handle_replconf(conn, args);
    }

    void cmd_role(ClientConnection &conn, const std::vector<std::string> &args, CommandContext &)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "role");
            return;
        }
        replication_role_reply(conn);
    }

    const std::unordered_map<std::string, CommandSpec> &command_table()
    {
        static const std::unordered_map<std::string, CommandSpec> table = {
            {"PING", {cmd_ping, false, -1, 0, 0, 0}},
            {"ECHO", {cmd_echo, false, 2, 0, 0, 0}},
            {"SET", {cmd_set, true, -3, 1, 1, 1}},
            {"GET", {cmd_get, false, 2, 1, 1, 1}},
            {"DEL", {cmd_del, true, -2, 1, -1, 1}},
            {"EXISTS", {cmd_exists, false, -2, 1, -1, 1}},
            {"EXPIRE", {cmd_expire, true, 3, 1, 1, 1}},
            {"PEXPIRE", {cmd_pexpire, true, 3, 1, 1, 1}},
            {"EXPIREAT", {cmd_expireat, true, 3, 1, 1, 1}},
            {"PEXPIREAT", {cmd_pexpireat, true, 3, 1, 1, 1}},
            {"TTL", {cmd_ttl, false, 2, 1, 1, 1}},
            {"PTTL", {cmd_pttl, false, 2, 1, 1, 1}},
            {"PERSIST", {cmd_persist, true, 2, 1, 1, 1}},
            {"TYPE", {cmd_type, false, 2, 1, 1, 1}},
            {"KEYS", {cmd_keys, false, 2, 0, 0, 0}},
            {"DBSIZE", {cmd_dbsize, false, 1, 0, 0, 0}},
            {"FLUSHALL", {cmd_flushall, true, -1, 0, 0, 0}},
            {"SELECT", {cmd_select, false, 2, 0, 0, 0}},
            {"QUIT", {cmd_quit, false, -1, 0, 0, 0}},
            {"COMMAND", {cmd_command, false, -1, 0, 0, 0}},
            {"CONFIG", {cmd_config, false, -2, 0, 0, 0}},
            {"SAVE", {cmd_save, false, 1, 0, 0, 0}},
            {"BGSAVE", {cmd_bgsave, false, 1, 0, 0, 0}},
            {"LASTSAVE", {cmd_lastsave, false, 1, 0, 0, 0}},
            {"INFO", {cmd_info, false, -1, 0, 0, 0}},
            {"REPLICAOF", {cmd_replicaof, false, 3, 0, 0, 0}},
            {"SLAVEOF", {cmd_replicaof, false, 3, 0, 0, 0}},
            {"PSYNC", {cmd_psync, false, 3, 0, 0, 0}},
            {"REPLCONF", {cmd_replconf, false, -1, 0, 0, 0}},
            {"ROLE", {cmd_role, false, 1, 0, 0, 0}},
            {"INCR", {cmd_incr, true, 2, 1, 1, 1}},
            {"DECR", {cmd_decr, true, 2, 1, 1, 1}},
            {"INCRBY", {cmd_incrby, true, 3, 1, 1, 1}},
            {"DECRBY", {cmd_decrby, true, 3, 1, 1, 1}},
            {"APPEND", {cmd_append, true, 3, 1, 1, 1}},
            {"STRLEN", {cmd_strlen, false, 2, 1, 1, 1}},
            {"MSET", {cmd_mset, true, -3, 1, -1, 2}},
            {"MGET", {cmd_mget, false, -2, 1, -1, 1}},
            {"HSET", {cmd_hset, true, -4, 1, 1, 1}},
            {"HGET", {cmd_hget, false, 3, 1, 1, 1}},
            {"HDEL", {cmd_hdel, true, -3, 1, 1, 1}},
            {"HGETALL", {cmd_hgetall, false, 2, 1, 1, 1}},
            {"HEXISTS", {cmd_hexists, false, 3, 1, 1, 1}},
            {"HLEN", {cmd_hlen, false, 2, 1, 1, 1}},
            {"LPUSH", {cmd_lpush, true, -3, 1, 1, 1}},
            {"RPUSH", {cmd_rpush, true, -3, 1, 1, 1}},
            {"LPOP", {cmd_lpop, true, -2, 1, 1, 1}},
            {"RPOP", {cmd_rpop, true, -2, 1, 1, 1}},
            {"LRANGE", {cmd_lrange, false, 4, 1, 1, 1}},
            {"LLEN", {cmd_llen, false, 2, 1, 1, 1}},
            {"ZADD", {cmd_zadd, true, -4, 1, 1, 1}},
            {"ZSCORE", {cmd_zscore, false, 3, 1, 1, 1}},
            {"ZRANK", {cmd_zrank, false, 3, 1, 1, 1}},
            {"ZINCRBY", {cmd_zincrby, true, 4, 1, 1, 1}},
            {"ZRANGE", {cmd_zrange, false, -4, 1, 1, 1}},
            {"ZREM", {cmd_zrem, true, -3, 1, 1, 1}},
            {"ZCARD", {cmd_zcard, false, 2, 1, 1, 1}},
        };
        return table;
    }

} // namespace

bool keyspace_delete(const std::string &key)
{
    bool removed = false;
    removed |= g_string_store.del(key);
    removed |= g_hash_store.del(key);
    removed |= g_list_store.del(key);
    removed |= g_zset_store.del(key);
    return removed;
}

void set_write_observer(WriteObserver observer)
{
    g_write_observer = std::move(observer);
}

void record_write(const std::vector<std::string> &argv)
{
    if (aof_is_replaying())
        return; // replaying our own log: already durable, nothing to count
    aof_log(argv);
    persistence_note_write();
    replication_feed(argv);
    if (g_write_observer)
        g_write_observer(argv);
}

long long total_commands_processed()
{
    return g_commands_processed;
}

std::vector<std::string> command_names()
{
    std::vector<std::string> names;
    for (const auto &kv : command_table())
        names.push_back(kv.first);
    std::sort(names.begin(), names.end());
    return names;
}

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

    // A follower takes writes only from its master (and from its own AOF
    // replay at startup); everyone else may read.
    if (it->second.is_write && replication_is_follower() && !conn.is_master_link && !aof_is_replaying())
    {
        send_error(conn, "READONLY You can't write against a read only replica.");
        return;
    }

    ++g_commands_processed;
    CommandContext ctx;
    it->second.handler(conn, args, ctx);

    if (ctx.mutated)
    {
        if (ctx.records.empty())
            record_write(args);
        else
            for (const auto &record : ctx.records)
                record_write(record);
    }
}
