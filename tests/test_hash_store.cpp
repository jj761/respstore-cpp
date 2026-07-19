#include "command_dispatch.h"
#include "resp_parser.h"

#include <cstdio>
#include <string>
#include <vector>

namespace
{

    int g_total = 0;
    int g_passed = 0;

    void check(bool condition, const std::string &test_name)
    {
        ++g_total;
        if (condition)
        {
            ++g_passed;
            std::printf("[PASS] %s\n", test_name.c_str());
        }
        else
        {
            std::printf("[FAIL] %s\n", test_name.c_str());
        }
    }

    std::string run(ClientConnection &conn, const std::vector<std::string> &args)
    {
        conn.write_buffer.clear();
        execute_command(conn, args);
        return conn.write_buffer;
    }

    void test_hset_basic()
    {
        ClientConnection conn;
        check(run(conn, {"HSET", "h1", "f1", "v1"}) == ":1\r\n", "HSET on a new field in a new hash returns 1");
        check(run(conn, {"HSET", "h1", "f1", "v2"}) == ":0\r\n", "HSET overwriting an existing field returns 0");
        check(run(conn, {"HSET", "h1", "f2", "v3"}) == ":1\r\n", "HSET on a second new field returns 1");
        check(run(conn, {"HSET", "h1"}) == "-ERR wrong number of arguments for 'hset' command\r\n",
              "HSET with no field/value pair is a wrong-arity error");
        check(run(conn, {"HSET", "h1", "f3"}) == "-ERR wrong number of arguments for 'hset' command\r\n",
              "HSET with an incomplete field/value pair is a wrong-arity error");
    }

    void test_hset_multi_field()
    {
        ClientConnection conn;
        check(run(conn, {"HSET", "h2", "a", "1", "b", "2", "c", "3"}) == ":3\r\n",
              "HSET with three new field/value pairs in one call returns 3");
        check(run(conn, {"HSET", "h2", "a", "99", "d", "4"}) == ":1\r\n",
              "HSET mixing an overwrite and a new field in one call counts only the new field");
        check(run(conn, {"HGET", "h2", "a"}) == "$2\r\n99\r\n", "overwritten field a reflects the new value");
        check(run(conn, {"HGET", "h2", "d"}) == "$1\r\n4\r\n", "newly added field d is readable");
    }

    void test_hget()
    {
        ClientConnection conn;
        run(conn, {"HSET", "h3", "name", "jithin"});
        check(run(conn, {"HGET", "h3", "name"}) == "$6\r\njithin\r\n", "HGET returns the stored value");
        check(run(conn, {"HGET", "h3", "nosuchfield"}) == "$-1\r\n",
              "HGET on a missing field in an existing hash returns null bulk");
        check(run(conn, {"HGET", "nosuchhash", "f"}) == "$-1\r\n",
              "HGET on a missing hash key returns null bulk");
        check(run(conn, {"HGET", "h3"}) == "-ERR wrong number of arguments for 'hget' command\r\n",
              "HGET with no field arg is a wrong-arity error");
    }

    void test_hexists()
    {
        ClientConnection conn;
        run(conn, {"HSET", "h4", "f1", "v1"});
        check(run(conn, {"HEXISTS", "h4", "f1"}) == ":1\r\n", "HEXISTS on a present field returns 1");
        check(run(conn, {"HEXISTS", "h4", "nosuchfield"}) == ":0\r\n", "HEXISTS on a missing field returns 0");
        check(run(conn, {"HEXISTS", "nosuchhash", "f1"}) == ":0\r\n", "HEXISTS on a missing hash key returns 0");
        check(run(conn, {"HEXISTS", "h4"}) == "-ERR wrong number of arguments for 'hexists' command\r\n",
              "HEXISTS with no field arg is a wrong-arity error");
    }

    void test_hgetall()
    {
        ClientConnection conn;
        check(run(conn, {"HGETALL", "nosuchhash"}) == "*0\r\n",
              "HGETALL on a missing hash key returns an empty array, not a null array");

        run(conn, {"HSET", "h5", "only", "field"});
        check(run(conn, {"HGETALL", "h5"}) == "*2\r\n$4\r\nonly\r\n$5\r\nfield\r\n",
              "HGETALL on a single-field hash returns the exact flattened field/value array");

        run(conn, {"HSET", "h6", "a", "1", "b", "2"});
        std::string reply = run(conn, {"HGETALL", "h6"});
        check(reply.rfind("*4\r\n", 0) == 0, "HGETALL on a two-field hash returns array header *4");
        check(reply.find("$1\r\na\r\n") != std::string::npos, "HGETALL result contains field a");
        check(reply.find("$1\r\n1\r\n") != std::string::npos, "HGETALL result contains value 1 for field a");
        check(reply.find("$1\r\nb\r\n") != std::string::npos, "HGETALL result contains field b");
        check(reply.find("$1\r\n2\r\n") != std::string::npos, "HGETALL result contains value 2 for field b");

        check(run(conn, {"HGETALL", "h6", "extra"}) == "-ERR wrong number of arguments for 'hgetall' command\r\n",
              "HGETALL with an extra arg is a wrong-arity error");
    }

    void test_hdel_partial()
    {
        ClientConnection conn;
        run(conn, {"HSET", "h7", "f1", "v1", "f2", "v2", "f3", "v3"});
        check(run(conn, {"HDEL", "h7", "f2"}) == ":1\r\n", "HDEL removing one existing field returns 1");
        check(run(conn, {"HEXISTS", "h7", "f2"}) == ":0\r\n", "removed field no longer exists");
        check(run(conn, {"HEXISTS", "h7", "f1"}) == ":1\r\n", "sibling field survives a partial HDEL");
        check(run(conn, {"HDEL", "h7", "nosuchfield"}) == ":0\r\n",
              "HDEL on a field that never existed returns 0, not an error");
    }

    void test_hdel_last_field_erases_key()
    {
        ClientConnection conn;
        run(conn, {"HSET", "h8", "only", "field"});
        check(run(conn, {"HDEL", "h8", "only"}) == ":1\r\n", "HDEL removing the only field returns 1");
        check(run(conn, {"HGETALL", "h8"}) == "*0\r\n",
              "hash with zero fields left is fully gone, same as a hash that never existed");
        check(run(conn, {"HEXISTS", "h8", "only"}) == ":0\r\n", "HEXISTS on the now-erased key returns 0");
        check(run(conn, {"HDEL", "h8", "only"}) == ":0\r\n", "HDEL on an already-erased key returns 0, not an error");
    }

    void test_hdel_multi_field()
    {
        ClientConnection conn;
        run(conn, {"HSET", "h9", "a", "1", "b", "2", "c", "3"});
        check(run(conn, {"HDEL", "h9", "a", "b", "nosuchfield"}) == ":2\r\n",
              "HDEL with multiple fields in one call, one nonexistent, counts only the real removals");
        check(run(conn, {"HGETALL", "h9"}) == "*2\r\n$1\r\nc\r\n$1\r\n3\r\n",
              "remaining field c=3 is the only survivor after the multi-field HDEL");
        check(run(conn, {"HDEL", "h9"}) == "-ERR wrong number of arguments for 'hdel' command\r\n",
              "HDEL with no field args is a wrong-arity error");
    }

    void test_string_commands_unaffected()
    {
        // Regression check: Phase 4 hash additions must not disturb Phase 2
        // string commands, since they share command_dispatch.cpp.
        ClientConnection conn;
        check(run(conn, {"SET", "sk", "sv"}) == "+OK\r\n", "SET still works after hash command additions");
        check(run(conn, {"GET", "sk"}) == "$2\r\nsv\r\n", "GET still works after hash command additions");
        check(run(conn, {"INCR", "sctr"}) == ":1\r\n", "INCR still works after hash command additions");
    }

} // namespace

int main()
{
    test_hset_basic();
    test_hset_multi_field();
    test_hget();
    test_hexists();
    test_hgetall();
    test_hdel_partial();
    test_hdel_last_field_erases_key();
    test_hdel_multi_field();
    test_string_commands_unaffected();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}