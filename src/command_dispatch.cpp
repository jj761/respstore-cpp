#include "command_dispatch.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace
{

    StringStore g_string_store;
    HashStore g_hash_store;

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
            if (g_string_store.del(args[i]))
            {
                ++count;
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
            if (g_string_store.exists(args[i]))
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
        send_integer(conn, g_string_store.expire(args[1], seconds) ? 1 : 0);
    }

    void cmd_ttl(ClientConnection &conn, const std::vector<std::string> &args)
    {
        if (args.size() != 2)
        {
            send_wrong_arity(conn, "ttl");
            return;
        }
        send_integer(conn, g_string_store.ttl(args[1]));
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
            {"INCR", {cmd_incr, true}},
            {"DECR", {cmd_decr, true}},
            {"APPEND", {cmd_append, true}},
            {"STRLEN", {cmd_strlen, false}},
            {"HSET", {cmd_hset, true}},
            {"HGET", {cmd_hget, false}},
            {"HDEL", {cmd_hdel, true}},
            {"HGETALL", {cmd_hgetall, false}},
            {"HEXISTS", {cmd_hexists, false}},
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