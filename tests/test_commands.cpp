// Command coverage: every command added for redis-cli and
// redis-benchmark compatibility, checked against the exact replies Redis 7
// gives for the same input.

#include "test_util.h"
#include "command_dispatch.h"
#include "resp_parser.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    std::string run(ClientConnection &conn, const std::vector<std::string> &args)
    {
        conn.write_buffer.clear();
        execute_command(conn, args);
        return conn.write_buffer;
    }

    void reset()
    {
        ClientConnection c;
        run(c, {"FLUSHALL"});
    }

    void test_incrby_decrby()
    {
        reset();
        ClientConnection c;
        check(run(c, {"INCRBY", "n", "5"}) == ":5\r\n", "INCRBY creates the key");
        check(run(c, {"INCRBY", "n", "-7"}) == ":-2\r\n", "INCRBY with a negative delta");
        check(run(c, {"DECRBY", "n", "3"}) == ":-5\r\n", "DECRBY");
        check(run(c, {"INCRBY", "n", "abc"}) == "-ERR value is not an integer or out of range\r\n",
              "INCRBY with a non-integer delta");
        check(run(c, {"INCRBY", "n", "05"}) == "-ERR value is not an integer or out of range\r\n",
              "INCRBY uses strict integer parsing");
        check(run(c, {"DECRBY", "n", "-9223372036854775808"}) == "-ERR decrement would overflow\r\n",
              "DECRBY LLONG_MIN cannot be negated");
        run(c, {"SET", "big", "9223372036854775800"});
        check(run(c, {"INCRBY", "big", "100"}) == "-ERR increment or decrement would overflow\r\n",
              "INCRBY overflow");
        check(run(c, {"INCRBY", "n"}) == "-ERR wrong number of arguments for 'incrby' command\r\n",
              "INCRBY arity");
        run(c, {"RPUSH", "l", "x"});
        check(run(c, {"DECRBY", "l", "1"}).rfind("-WRONGTYPE", 0) == 0, "DECRBY on a list -> WRONGTYPE");
    }

    void test_mset_mget()
    {
        reset();
        ClientConnection c;
        check(run(c, {"MSET", "a", "1", "b", "2"}) == "+OK\r\n", "MSET");
        check(run(c, {"MGET", "a", "b", "missing"}) == "*3\r\n$1\r\n1\r\n$1\r\n2\r\n$-1\r\n", "MGET with a missing key");
        check(run(c, {"MSET", "a"}) == "-ERR wrong number of arguments for 'mset' command\r\n", "MSET arity (odd)");
        check(run(c, {"MSET", "a", "1", "b"}) == "-ERR wrong number of arguments for 'mset' command\r\n",
              "MSET arity (unpaired)");
        check(run(c, {"MGET"}) == "-ERR wrong number of arguments for 'mget' command\r\n", "MGET arity");
        run(c, {"HSET", "h", "f", "v"});
        check(run(c, {"MGET", "a", "h"}) == "*2\r\n$1\r\n1\r\n$-1\r\n", "MGET returns nil for a non-string key");
        check(run(c, {"MSET", "h", "now-a-string"}) == "+OK\r\n", "MSET overwrites a key of another type");
        check(run(c, {"TYPE", "h"}) == "+string\r\n", "the overwritten key is a string");
        run(c, {"SET", "t", "x", "EX", "100"});
        run(c, {"MSET", "t", "y"});
        check(run(c, {"TTL", "t"}) == ":-1\r\n", "MSET clears an existing TTL, like SET");
        check(run(c, {"MSET", "dup", "1", "dup", "2"}) == "+OK\r\n" && run(c, {"GET", "dup"}) == "$1\r\n2\r\n",
              "MSET with a repeated key keeps the last value");
    }

    void test_hlen_zcard()
    {
        reset();
        ClientConnection c;
        run(c, {"HSET", "h", "a", "1", "b", "2"});
        check(run(c, {"HLEN", "h"}) == ":2\r\n", "HLEN");
        check(run(c, {"HLEN", "nope"}) == ":0\r\n", "HLEN of a missing key");
        run(c, {"ZADD", "z", "1", "a", "2", "b", "3", "c"});
        check(run(c, {"ZCARD", "z"}) == ":3\r\n", "ZCARD");
        check(run(c, {"ZCARD", "nope"}) == ":0\r\n", "ZCARD of a missing key");
        check(run(c, {"ZCARD", "h"}).rfind("-WRONGTYPE", 0) == 0, "ZCARD on a hash -> WRONGTYPE");
        check(run(c, {"HLEN", "z"}).rfind("-WRONGTYPE", 0) == 0, "HLEN on a zset -> WRONGTYPE");
        check(run(c, {"HLEN"}) == "-ERR wrong number of arguments for 'hlen' command\r\n", "HLEN arity");
    }

    void test_dbsize_flushall_keys()
    {
        reset();
        ClientConnection c;
        check(run(c, {"DBSIZE"}) == ":0\r\n", "DBSIZE of an empty keyspace");
        run(c, {"SET", "user:1", "a"});
        run(c, {"SET", "user:2", "b"});
        run(c, {"HSET", "user:10", "f", "v"});
        run(c, {"RPUSH", "queue", "x"});
        run(c, {"ZADD", "board", "1", "m"});
        check(run(c, {"DBSIZE"}) == ":5\r\n", "DBSIZE counts keys of every type");

        auto keys = [&](const std::string &pattern)
        {
            ClientConnection k;
            execute_command(k, {"KEYS", pattern});
            // Decode the array of bulk strings and sort (order is unspecified).
            std::vector<std::string> out;
            std::string &b = k.write_buffer;
            size_t p = b.find("\r\n") + 2;
            while (p < b.size())
            {
                size_t e = b.find("\r\n", p);
                size_t n = std::stoul(b.substr(p + 1, e - p - 1));
                out.push_back(b.substr(e + 2, n));
                p = e + 2 + n + 2;
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        check(keys("*").size() == 5, "KEYS * lists every key");
        check(keys("user:?") == std::vector<std::string>({"user:1", "user:2"}), "KEYS with ?");
        check(keys("user:*") == std::vector<std::string>({"user:1", "user:10", "user:2"}), "KEYS with *");
        check(keys("user:[12]") == std::vector<std::string>({"user:1", "user:2"}), "KEYS with a class");
        check(keys("user:[^1]") == std::vector<std::string>({"user:2"}), "KEYS with a negated class");
        check(keys("[a-c]oard") == std::vector<std::string>({"board"}), "KEYS with a range");
        check(keys("nomatch*").empty(), "KEYS with no match");
        run(c, {"SET", "star*", "x"});
        check(keys("star\\*") == std::vector<std::string>({"star*"}), "KEYS with an escaped *");

        run(c, {"SET", "short", "x", "PX", "1"});
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::vector<std::string> all = keys("*");
        check(std::find(all.begin(), all.end(), "short") == all.end(), "KEYS skips expired keys");

        check(run(c, {"FLUSHALL"}) == "+OK\r\n", "FLUSHALL");
        check(run(c, {"DBSIZE"}) == ":0\r\n", "FLUSHALL empties every store");
        check(run(c, {"FLUSHALL", "ASYNC"}) == "+OK\r\n", "FLUSHALL ASYNC accepted (runs synchronously)");
        check(run(c, {"FLUSHALL", "bogus"}) == "-ERR syntax error\r\n", "FLUSHALL with a bad option");
    }

    void test_select_quit_command_config()
    {
        ClientConnection c;
        check(run(c, {"SELECT", "0"}) == "+OK\r\n", "SELECT 0");
        check(run(c, {"SELECT", "1"}) == "-ERR DB index is out of range\r\n", "SELECT 1 refused");
        check(run(c, {"SELECT", "x"}) == "-ERR value is not an integer or out of range\r\n", "SELECT x");

        ClientConnection q;
        check(run(q, {"QUIT"}) == "+OK\r\n" && q.close_after_flush, "QUIT replies +OK and closes after the reply");

        std::string count = run(c, {"COMMAND", "COUNT"});
        check(count.size() > 1 && count[0] == ':' && std::stoll(count.substr(1)) >= 40, "COMMAND COUNT");
        check(run(c, {"COMMAND", "DOCS"}) == "*0\r\n", "COMMAND DOCS answers with an empty list");
        std::string all = run(c, {"COMMAND"});
        check(all.rfind("*", 0) == 0 && all.find("$3\r\nget\r\n") != std::string::npos,
              "COMMAND lists commands with their names");

        check(run(c, {"CONFIG", "GET", "appendonly"}) == "*2\r\n$10\r\nappendonly\r\n$3\r\nyes\r\n",
              "CONFIG GET appendonly");
        check(run(c, {"CONFIG", "GET", "save"}) == "*2\r\n$4\r\nsave\r\n$0\r\n\r\n", "CONFIG GET save");
        check(run(c, {"CONFIG", "GET", "nonexistent"}) == "*0\r\n", "CONFIG GET of an unknown parameter");
        std::string many = run(c, {"CONFIG", "GET", "append*"});
        check(many.rfind("*4\r\n", 0) == 0, "CONFIG GET with a glob (appendonly, appendfsync)");
        check(run(c, {"CONFIG", "SET", "x", "y"}).rfind("-ERR", 0) == 0, "CONFIG SET is not supported");
    }

    void test_info_sections()
    {
        reset();
        ClientConnection c;
        run(c, {"SET", "a", "1"});
        run(c, {"SET", "b", "1", "EX", "100"});
        std::string info = run(c, {"INFO", "keyspace"});
        check(info.find("db0:keys=2,expires=1") != std::string::npos, "INFO keyspace: keys and expires");
        std::string mem = run(c, {"INFO", "memory"});
        check(mem.find("used_memory:") != std::string::npos, "INFO memory has used_memory");
        std::string stats = run(c, {"INFO", "stats"});
        check(stats.find("expired_keys:") != std::string::npos, "INFO stats has expired_keys");
        std::string everything = run(c, {"INFO"});
        for (const char *section : {"# Server", "# Clients", "# Memory", "# Persistence", "# Stats",
                                    "# Replication", "# Keyspace"})
            check(everything.find(section) != std::string::npos, std::string("INFO includes ") + section);
    }
    // The command list in README.md (between the <!-- commands --> markers)
    // must name exactly the commands in the command table.
    void test_readme_lists_every_command()
    {
        std::ifstream in(std::string(RESPSTORE_SOURCE_DIR) + "/README.md");
        std::stringstream ss;
        ss << in.rdbuf();
        std::string readme = ss.str();
        size_t begin = readme.find("<!-- commands -->");
        size_t end = readme.find("<!-- /commands -->");
        check(begin != std::string::npos && end != std::string::npos && begin < end,
              "README.md has a <!-- commands --> section");
        if (begin == std::string::npos || end == std::string::npos || begin >= end)
            return;
        std::string section = readme.substr(begin, end - begin);

        std::set<std::string> listed;
        size_t pos = 0;
        while ((pos = section.find('`', pos)) != std::string::npos)
        {
            size_t close = section.find('`', pos + 1);
            if (close == std::string::npos)
                break;
            listed.insert(section.substr(pos + 1, close - pos - 1));
            pos = close + 1;
        }
        std::vector<std::string> names = command_names();
        std::set<std::string> table(names.begin(), names.end());

        std::string missing, extra;
        for (const auto &n : table)
            if (!listed.count(n))
                missing += " " + n;
        for (const auto &n : listed)
            if (!table.count(n))
                extra += " " + n;
        check(missing.empty(), "README lists every command in the table" +
                                   (missing.empty() ? std::string() : " (missing:" + missing + ")"));
        check(extra.empty(), "README lists no command the server lacks" +
                                 (extra.empty() ? std::string() : " (unknown:" + extra + ")"));
    }
} // namespace

int main()
{
    test_incrby_decrby();
    test_mset_mget();
    test_hlen_zcard();
    test_dbsize_flushall_keys();
    test_select_quit_command_config();
    test_info_sections();
    test_readme_lists_every_command();
    return test_summary();
}
