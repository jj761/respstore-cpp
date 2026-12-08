#include "command_dispatch.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"
#include "aof.h"
#include "persistence.h"
#include "rdb.h"
#include "server.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>

// ---------------------------------------------------------------------------
// The four datastore instances. Formerly anonymous-namespace statics local
// to this file; moved to file scope (external linkage, matching the extern
// declarations in command_dispatch.h) so rdb.cpp can walk them via
// for_each()/load_raw() for RDB save/load, without duplicating dispatch
// logic. Same rationale and pattern as the Server* global in server.h.
// ---------------------------------------------------------------------------
StringStore g_string_store;
HashStore g_hash_store;
ListStore g_list_store;
ZsetStore g_zset_store;

// Current wall-clock time in milliseconds since the Unix epoch, used for
// computing PEXPIREAT's absolute timestamp (AOF) and, now, RDB's TTL
// representation. Deliberately system_clock, not steady_clock --
// steady_clock has no defined relationship to wall-clock time (see
// string_store.h's own comment on this), so it cannot produce a timestamp
// that means anything on a fresh process after a restart. This is a
// genuinely separate clock reading from the steady_clock-based expires_at
// each store computes for its own live in-memory TTL tracking; the two are
// not expected to agree bit-for-bit, only to represent the same real-world
// instant. Formerly anonymous-namespace-local; moved to file scope
// (external linkage, matching command_dispatch.h) so rdb.cpp can reuse it.
long long wall_clock_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

namespace
{

    // Cross-type keyspace lookup for DEL/EXISTS/EXPIRE/TTL/TYPE/PEXPIREAT.
    //
    // The four stores are independent maps -- nothing prevents the same key
    // string from existing in more than one store simultaneously (e.g. SET
    // foo bar followed by LPUSH foo x both succeed today). That's a known,
    // deliberately out-of-scope gap (see project notes), not something this
    // helper fixes. What this helper does is give these commands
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
    void send_array(ClientConnection &conn, const std::vector<std::string> &items) { conn.write_buffer += encode_resp_array(items); }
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

    bool parse_strict_double(const std::string &s, double &out)
    {
        if (s.empty())
        {
            return false;
        }
        auto result = std::from_chars(s.data(), s.data() + s.size(), out);
        return result.ec == std::errc() && result.ptr == s.data() + s.size();
    }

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

    // SET key value [EX seconds | PX milliseconds] [NX | XX]
    //
    // AOF logging (Phase 5): SET self-logs (CommandSpec::self_logs_aof =
    // true for this command; execute_command() does NOT also log it
    // generically). This is necessary, not a style choice: NX/XX can make
    // this handler return without ever calling g_string_store.set() (e.g.
    // SET ... NX on a key that already exists). If execute_command() had
    // instead logged the raw args generically after every is_write
    // handler runs, or if this function queried the store's ttl() after
    // the fact to decide what to log, either approach would risk logging
    // a mutation that never happened, or -- worse, in the query-after
    // case -- attaching a bogus PEXPIREAT derived from some *other*,
    // pre-existing key's unrelated TTL. Logging happens here, inline,
    // only once we know a real mutation occurred, using the exact
    // ex_seconds/px_millis values already parsed above -- not a second,
    // possibly-inconsistent read of anything.
    //
    // EX/PX are relative durations and are never logged verbatim: they are
    // rewritten into a separate PEXPIREAT entry using an absolute
    // wall-clock timestamp (wall_clock_now_ms() + the parsed duration), so
    // AOF replay restores the real remaining TTL rather than restarting
    // the full original duration at replay time. The stored SET entry
    // itself has its flags (EX/PX/NX/XX) stripped down to plain
    // "SET key value" before logging -- replay doesn't need NX/XX once we
    // already know the write succeeded, and the TTL is carried separately
    // by the PEXPIREAT entry, not by EX/PX on the logged SET.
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

        // Real mutation confirmed past this point -- safe to log.
        aof_log({"SET", key, value});
        if (has_ex)
        {
            long long abs_ms = wall_clock_now_ms() + ex_seconds * 1000;
            aof_log({"PEXPIREAT", key, std::to_string(abs_ms)});
        }
        else if (has_px)
        {
            long long abs_ms = wall_clock_now_ms() + px_millis;
            aof_log({"PEXPIREAT", key, std::to_string(abs_ms)});
        }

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

    // EXPIRE key seconds
    //
    // AOF logging (Phase 5): EXPIRE self-logs (CommandSpec::self_logs_aof =
    // true), same rationale as SET above. EXPIRE's seconds argument is
    // relative to "now" -- logging it verbatim and replaying it later
    // would restart the full original duration at replay time instead of
    // restoring the real remaining TTL. Only logged when expire() actually
    // returns true (a real key was found and mutated); a false return
    // (missing key) logs nothing, since nothing happened.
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

        if (ok)
        {
            long long abs_ms = wall_clock_now_ms() + seconds * 1000;
            aof_log({"PEXPIREAT", key, std::to_string(abs_ms)});
        }

        send_integer(conn, ok ? 1 : 0);
    }

    // PEXPIREAT key abs_ms
    //
    // New this session (Phase 5): sets an absolute expiry timestamp
    // (milliseconds since the Unix epoch, wall-clock). This is the form
    // EXPIRE/SET-with-EX/PX get rewritten into before being written to the
    // AOF (see cmd_set/cmd_expire above), so AOF replay can restore the
    // real remaining TTL regardless of how much wall-clock time passed
    // between the original write and replay. Also directly callable by a
    // client like any other command -- real Redis exposes PEXPIREAT too.
    //
    // Internally converts the absolute timestamp to a relative
    // seconds-from-now value, since every store's expire() only accepts a
    // relative second count (not changed here -- out of scope for this
    // task). The conversion floors (truncates toward zero) rather than
    // rounds, so a key set to expire at a given instant will, after a
    // ms-to-seconds conversion, expire at or slightly before that instant
    // -- never after. A timestamp already in the past converts to
    // seconds <= 0, which the stores already treat as an immediately
    // (lazily, on next access) expired key -- same documented behavior as
    // EXPIRE with a non-positive seconds value.
    //
    // Always logged verbatim by the generic post-handler path in
    // execute_command() (self_logs_aof is NOT set for this command) --
    // unlike EXPIRE, PEXPIREAT's own argument is already absolute-time-safe,
    // so no rewrite is needed before logging it.
    void cmd_pexpireat(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 3)
        {
            send_wrong_arity(conn, "pexpireat");
            return;
        }
        long long abs_ms = 0;
        if (!parse_strict_ll(args[2], abs_ms))
        {
            send_error(conn, "ERR value is not an integer or out of range");
            return;
        }

        long long remaining_ms = abs_ms - wall_clock_now_ms();
        long long seconds = remaining_ms > 0 ? (remaining_ms / 1000) : 0;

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

    void cmd_hset(ClientConnection &conn, const std::vector<std::string> &args)
    {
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

    // SAVE -- synchronous snapshot. Blocks the event loop until the
    // snapshot is durable (BGSAVE exists precisely to avoid that). The
    // ordering that makes it crash-safe lives in persistence.cpp.
    void cmd_save(ClientConnection &conn, const std::vector<std::string> &args)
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
    void cmd_bgsave(ClientConnection &conn, const std::vector<std::string> &args)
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
    void cmd_lastsave(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 1)
        {
            send_wrong_arity(conn, "lastsave");
            return;
        }
        send_integer(conn, persistence_info().last_save_time);
    }

    // INFO [section] -- "key:value" lines grouped under "# Section" headers,
    // the same text format redis-cli and client libraries expect.
    void cmd_info(ClientConnection &conn, const std::vector<std::string> &args)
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
            out += "\r\n";
        }
        send_bulk(conn, out);
    }

    const std::unordered_map<std::string, CommandSpec> &command_table()
    {
        static const std::unordered_map<std::string, CommandSpec> table = {
            {"PING", {cmd_ping, false}},
            {"ECHO", {cmd_echo, false}},
            {"SET", {cmd_set, true, true}},
            {"GET", {cmd_get, false}},
            {"DEL", {cmd_del, true}},
            {"EXISTS", {cmd_exists, false}},
            {"EXPIRE", {cmd_expire, true, true}},
            {"PEXPIREAT", {cmd_pexpireat, true}},
            {"TTL", {cmd_ttl, false}},
            {"TYPE", {cmd_type, false}},
            {"SAVE", {cmd_save, false}},
            {"BGSAVE", {cmd_bgsave, false}},
            {"LASTSAVE", {cmd_lastsave, false}},
            {"INFO", {cmd_info, false}},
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
        if (!it->second.self_logs_aof)
        {
            aof_log(args);
        }
        persistence_note_write();
        propagate_to_followers(args);
    }
}