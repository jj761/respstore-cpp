// Type safety and keyspace semantics (F6 in docs/BUGS.md).
//
// Part 1 checks the exact F6 reproduction and WRONGTYPE for every
// type-specific command. Part 2 is a model-based randomized test: random
// commands on a deliberately tiny key set (so types collide constantly) go
// to both execute_command() and a straightforward std::map model, and every
// reply must match. After each step the one-key-one-type invariant is
// checked by walking all four stores.

#include "test_util.h"
#include "command_dispatch.h"
#include "util/strconv.h"

#include <algorithm>
#include <cmath>
#include <charconv>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <variant>

namespace
{
    std::string run(ClientConnection &conn, const std::vector<std::string> &args)
    {
        conn.write_buffer.clear();
        execute_command(conn, args);
        return conn.write_buffer;
    }

    const std::string kWrongType = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";

    void test_f6_repro()
    {
        ClientConnection c;
        check(run(c, {"SET", "foo", "bar"}) == "+OK\r\n", "F6 SET foo bar");
        check(run(c, {"LPUSH", "foo", "x"}) == kWrongType, "F6 LPUSH on a string key replies WRONGTYPE");
        check(run(c, {"TYPE", "foo"}) == "+string\r\n", "F6 key is still a string");
        check(run(c, {"DEL", "foo"}) == ":1\r\n", "F6 DEL removes it");
        check(run(c, {"EXISTS", "foo"}) == ":0\r\n", "F6 nothing left behind after DEL");
        check(run(c, {"TYPE", "foo"}) == "+none\r\n", "F6 TYPE is none after DEL");
    }

    void test_wrongtype_everywhere()
    {
        ClientConnection c;
        run(c, {"SET", "s", "v"});
        run(c, {"HSET", "h", "f", "v"});
        run(c, {"RPUSH", "l", "a"});
        run(c, {"ZADD", "z", "1", "m"});

        struct Case
        {
            std::vector<std::string> cmd;
        };
        std::vector<Case> on_string = {{{"HSET", "s", "f", "v"}}, {{"HGET", "s", "f"}}, {{"HDEL", "s", "f"}},
                                       {{"HGETALL", "s"}}, {{"HEXISTS", "s", "f"}}, {{"LPUSH", "s", "x"}},
                                       {{"RPUSH", "s", "x"}}, {{"LPOP", "s"}}, {{"RPOP", "s"}},
                                       {{"LRANGE", "s", "0", "-1"}}, {{"LLEN", "s"}}, {{"ZADD", "s", "1", "m"}},
                                       {{"ZSCORE", "s", "m"}}, {{"ZRANK", "s", "m"}}, {{"ZINCRBY", "s", "1", "m"}},
                                       {{"ZRANGE", "s", "0", "-1"}}, {{"ZREM", "s", "m"}}};
        bool all = true;
        for (const auto &cs : on_string)
            all = all && run(c, cs.cmd) == kWrongType;
        check(all, "hash, list and zset commands on a string key all reply WRONGTYPE");

        std::vector<std::vector<std::string>> string_cmds = {{"GET", "h"}, {"INCR", "l"}, {"DECR", "z"},
                                                             {"APPEND", "h", "x"}, {"STRLEN", "l"}};
        all = true;
        for (const auto &cmd : string_cmds)
            all = all && run(c, cmd) == kWrongType;
        check(all, "string commands on non-string keys reply WRONGTYPE");

        check(run(c, {"LPUSH", "h", "x"}) == kWrongType && run(c, {"ZADD", "l", "1", "m"}) == kWrongType &&
                  run(c, {"HSET", "z", "f", "v"}) == kWrongType,
              "collection commands on another collection type reply WRONGTYPE");

        check(run(c, {"TYPE", "s"}) == "+string\r\n" && run(c, {"TYPE", "h"}) == "+hash\r\n" &&
                  run(c, {"TYPE", "l"}) == "+list\r\n" && run(c, {"TYPE", "z"}) == "+zset\r\n",
              "rejected commands changed no types");

        // SET overwrites any type, and drops the old value completely.
        check(run(c, {"SET", "l", "now-a-string"}) == "+OK\r\n", "SET on a list key succeeds");
        check(run(c, {"TYPE", "l"}) == "+string\r\n" && run(c, {"GET", "l"}) == "$12\r\nnow-a-string\r\n",
              "SET replaced the list with a string");
        check(run(c, {"DEL", "l"}) == ":1\r\n" && run(c, {"EXISTS", "l"}) == ":0\r\n",
              "no list remains hidden under the key after SET + DEL");
        check(run(c, {"SET", "z", "v", "NX"}) == "$-1\r\n" && run(c, {"TYPE", "z"}) == "+zset\r\n",
              "SET NX sees keys of every type");
        check(run(c, {"SET", "h", "v", "XX"}) == "+OK\r\n" && run(c, {"TYPE", "h"}) == "+string\r\n",
              "SET XX overwrites a key of another type");
    }

    // --- Model ---------------------------------------------------------------

    using Str = std::string;
    using Hash = std::map<std::string, std::string>;
    using List = std::deque<std::string>;
    using Zset = std::map<std::string, double>;
    using Value = std::variant<Str, Hash, List, Zset>;

    std::string bulk(const std::string &s) { return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n"; }
    std::string integer(long long n) { return ":" + std::to_string(n) + "\r\n"; }
    const std::string kNil = "$-1\r\n";
    const std::string kOk = "+OK\r\n";
    std::string array(const std::vector<std::string> &items)
    {
        std::string out = "*" + std::to_string(items.size()) + "\r\n";
        for (const auto &i : items)
            out += bulk(i);
        return out;
    }
    std::string fmt(double d)
    {
        if (std::isinf(d))
            return d > 0 ? "inf" : "-inf";
        char buf[64];
        auto r = std::to_chars(buf, buf + sizeof(buf), d);
        return std::string(buf, r.ptr);
    }

    std::vector<std::pair<std::string, double>> zsorted(const Zset &z)
    {
        std::vector<std::pair<std::string, double>> v(z.begin(), z.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b)
                  { return a.second != b.second ? a.second < b.second : a.first < b.first; });
        return v;
    }

    bool range(long long &start, long long &stop, long long len)
    {
        if (start < 0)
            start += len;
        if (stop < 0)
            stop += len;
        if (start < 0)
            start = 0;
        if (stop > len - 1)
            stop = len - 1;
        return !(len == 0 || start > stop || start >= len);
    }

    class Model
    {
    public:
        std::map<std::string, Value> kv;

        template <typename T>
        T *get(const std::string &k)
        {
            auto it = kv.find(k);
            return it == kv.end() ? nullptr : std::get_if<T>(&it->second);
        }
        bool wrong(const std::string &k, size_t idx)
        {
            auto it = kv.find(k);
            return it != kv.end() && it->second.index() != idx;
        }

        // Returns the expected RESP reply.
        std::string apply(const std::vector<std::string> &a)
        {
            const std::string &op = a[0];
            const std::string &k = a.size() > 1 ? a[1] : a[0];
            if (op == "SET")
            {
                kv[k] = Str(a[2]);
                return kOk;
            }
            if (op == "DEL")
                return integer(static_cast<long long>(kv.erase(k)));
            if (op == "EXISTS")
                return integer(kv.count(k) ? 1 : 0);
            if (op == "TYPE")
            {
                static const char *names[] = {"string", "hash", "list", "zset"};
                auto it = kv.find(k);
                return std::string("+") + (it == kv.end() ? "none" : names[it->second.index()]) + "\r\n";
            }
            // string commands
            if (op == "GET" || op == "INCR" || op == "APPEND" || op == "STRLEN")
            {
                if (wrong(k, 0))
                    return kWrongType;
                Str *s = get<Str>(k);
                if (op == "GET")
                    return s ? bulk(*s) : kNil;
                if (op == "STRLEN")
                    return integer(s ? static_cast<long long>(s->size()) : 0);
                if (op == "APPEND")
                {
                    if (!s)
                        kv[k] = Str("");
                    s = get<Str>(k);
                    *s += a[2];
                    return integer(static_cast<long long>(s->size()));
                }
                long long n = 0;
                if (s)
                {
                    if (!parse_redis_int(*s, n))
                        return "-ERR value is not an integer or out of range\r\n";
                }
                kv[k] = Str(std::to_string(n + 1));
                return integer(n + 1);
            }
            if (op == "HSET" || op == "HGET" || op == "HDEL" || op == "HEXISTS" || op == "HGETALL")
            {
                if (wrong(k, 1))
                    return kWrongType;
                Hash *h = get<Hash>(k);
                if (op == "HSET")
                {
                    if (!h)
                        kv[k] = Hash{};
                    h = get<Hash>(k);
                    bool added = h->count(a[2]) == 0;
                    (*h)[a[2]] = a[3];
                    return integer(added ? 1 : 0);
                }
                if (op == "HGET")
                    return h && h->count(a[2]) ? bulk(h->at(a[2])) : kNil;
                if (op == "HEXISTS")
                    return integer(h && h->count(a[2]) ? 1 : 0);
                if (op == "HGETALL")
                {
                    // Field order is unspecified; compared as a sorted set by the caller.
                    std::vector<std::string> items;
                    if (h)
                        for (const auto &kvp : *h)
                        {
                            items.push_back(kvp.first);
                            items.push_back(kvp.second);
                        }
                    return array(items);
                }
                long long removed = h ? static_cast<long long>(h->erase(a[2])) : 0;
                if (h && h->empty())
                    kv.erase(k);
                return integer(removed);
            }
            if (op == "LPUSH" || op == "RPUSH" || op == "LPOP" || op == "RPOP" || op == "LLEN" || op == "LRANGE")
            {
                if (wrong(k, 2))
                    return kWrongType;
                List *l = get<List>(k);
                if (op == "LPUSH" || op == "RPUSH")
                {
                    if (!l)
                        kv[k] = List{};
                    l = get<List>(k);
                    if (op == "LPUSH")
                        l->push_front(a[2]);
                    else
                        l->push_back(a[2]);
                    return integer(static_cast<long long>(l->size()));
                }
                if (op == "LLEN")
                    return integer(l ? static_cast<long long>(l->size()) : 0);
                if (op == "LRANGE")
                {
                    if (!l)
                        return array({});
                    long long s = std::stoll(a[2]), e = std::stoll(a[3]);
                    if (!range(s, e, static_cast<long long>(l->size())))
                        return array({});
                    return array(std::vector<std::string>(l->begin() + s, l->begin() + e + 1));
                }
                if (!l)
                    return kNil;
                std::string v = op == "LPOP" ? l->front() : l->back();
                if (op == "LPOP")
                    l->pop_front();
                else
                    l->pop_back();
                if (l->empty())
                    kv.erase(k);
                return bulk(v);
            }
            // zset commands
            if (wrong(k, 3))
                return kWrongType;
            Zset *z = get<Zset>(k);
            if (op == "ZADD")
            {
                if (!z)
                    kv[k] = Zset{};
                z = get<Zset>(k);
                bool added = z->count(a[3]) == 0;
                (*z)[a[3]] = std::stod(a[2]);
                return integer(added ? 1 : 0);
            }
            if (op == "ZINCRBY")
            {
                if (!z)
                    kv[k] = Zset{};
                z = get<Zset>(k);
                double v = (*z)[a[3]] + std::stod(a[2]);
                (*z)[a[3]] = v;
                return bulk(fmt(v));
            }
            if (op == "ZSCORE")
                return z && z->count(a[2]) ? bulk(fmt(z->at(a[2]))) : kNil;
            if (op == "ZRANK")
            {
                if (!z || !z->count(a[2]))
                    return kNil;
                auto v = zsorted(*z);
                for (size_t i = 0; i < v.size(); ++i)
                    if (v[i].first == a[2])
                        return integer(static_cast<long long>(i));
                return kNil;
            }
            if (op == "ZREM")
            {
                long long removed = z ? static_cast<long long>(z->erase(a[2])) : 0;
                if (z && z->empty())
                    kv.erase(k);
                return integer(removed);
            }
            // ZRANGE key start stop WITHSCORES
            if (!z)
                return array({});
            auto v = zsorted(*z);
            long long s = std::stoll(a[2]), e = std::stoll(a[3]);
            if (!range(s, e, static_cast<long long>(v.size())))
                return array({});
            std::vector<std::string> items;
            for (long long i = s; i <= e; ++i)
            {
                items.push_back(v[static_cast<size_t>(i)].first);
                items.push_back(fmt(v[static_cast<size_t>(i)].second));
            }
            return array(items);
        }
    };

    // Splits a flat RESP array of bulk strings into its items (for HGETALL,
    // whose order is unspecified).
    std::multiset<std::string> items_of(const std::string &resp)
    {
        std::multiset<std::string> out;
        size_t pos = resp.find("\r\n");
        if (pos == std::string::npos)
            return out;
        pos += 2;
        while (pos < resp.size())
        {
            size_t e = resp.find("\r\n", pos);
            size_t len = std::stoul(resp.substr(pos + 1, e - pos - 1));
            out.insert(resp.substr(e + 2, len));
            pos = e + 2 + len + 2;
        }
        return out;
    }

    // Walks all four stores: no key may live in more than one.
    bool invariant_holds(std::string &bad)
    {
        std::map<std::string, int> seen;
        std::vector<std::string> keys;
        g_string_store.collect_keys(keys);
        g_hash_store.collect_keys(keys);
        g_list_store.collect_keys(keys);
        g_zset_store.collect_keys(keys);
        for (const auto &k : keys)
            if (++seen[k] > 1)
            {
                bad = k;
                return false;
            }
        return true;
    }

    void clear_all()
    {
        g_string_store.clear();
        g_hash_store.clear();
        g_list_store.clear();
        g_zset_store.clear();
    }

    std::vector<std::string> random_command(std::mt19937 &rng)
    {
        static const char *ops[] = {"SET", "GET", "DEL", "EXISTS", "TYPE", "INCR", "APPEND", "STRLEN",
                                    "HSET", "HGET", "HDEL", "HEXISTS", "HGETALL", "LPUSH", "RPUSH", "LPOP",
                                    "RPOP", "LLEN", "LRANGE", "ZADD", "ZINCRBY", "ZSCORE", "ZRANK", "ZREM",
                                    "ZRANGE"};
        auto pick = [&rng](int n)
        { return std::uniform_int_distribution<int>(0, n - 1)(rng); };
        std::string op = ops[pick(25)];
        std::string key = "k" + std::to_string(pick(6)); // tiny key space: constant collisions
        std::string field = "f" + std::to_string(pick(4));
        std::string val = pick(3) == 0 ? std::to_string(pick(100)) : "v" + std::to_string(pick(50));
        std::string score = std::to_string(pick(10) - 3);
        std::string idx1 = std::to_string(pick(7) - 3), idx2 = std::to_string(pick(7) - 3);
        if (op == "SET" || op == "APPEND" || op == "LPUSH" || op == "RPUSH")
            return {op, key, val};
        if (op == "HSET")
            return {op, key, field, val};
        if (op == "HGET" || op == "HDEL" || op == "HEXISTS" || op == "ZSCORE" || op == "ZRANK" || op == "ZREM")
            return {op, key, op[0] == 'H' ? field : field};
        if (op == "ZADD" || op == "ZINCRBY")
            return {op, key, score, field};
        if (op == "LRANGE")
            return {op, key, idx1, idx2};
        if (op == "ZRANGE")
            return {op, key, idx1, idx2, "WITHSCORES"};
        return {op, key};
    }

    void test_model(unsigned seed, int steps)
    {
        clear_all();
        std::mt19937 rng(seed);
        Model model;
        ClientConnection c;
        for (int i = 0; i < steps; ++i)
        {
            auto cmd = random_command(rng);
            std::string expected = model.apply(cmd);
            std::string got = run(c, cmd);
            bool same = cmd[0] == "HGETALL" ? (got.substr(0, got.find("\r\n")) == expected.substr(0, expected.find("\r\n")) &&
                                               items_of(got) == items_of(expected))
                                            : got == expected;
            std::string bad;
            if (!same || !invariant_holds(bad))
            {
                std::string text;
                for (const auto &a : cmd)
                    text += a + " ";
                check(false, "model seed " + std::to_string(seed) + " step " + std::to_string(i) + ": " + text +
                                 "| expected " + expected + " | got " + got + (bad.empty() ? "" : " | key in two stores: " + bad));
                return;
            }
        }
        check(true, "model seed " + std::to_string(seed) + ": " + std::to_string(steps) +
                        " random commands match the reference model, invariant held throughout");
    }
} // namespace

int main()
{
    test_f6_repro();
    test_wrongtype_everywhere();
    for (unsigned seed = 1; seed <= 20; ++seed)
        test_model(seed, 100000);
    return test_summary();
}
