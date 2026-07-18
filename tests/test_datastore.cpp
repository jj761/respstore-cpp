#include "command_dispatch.h"
#include "resp_parser.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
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

    void test_ping_echo()
    {
        ClientConnection conn;
        check(run(conn, {"PING"}) == "+PONG\r\n", "PING with no args replies +PONG");
        check(run(conn, {"ping"}) == "+PONG\r\n", "PING is case-insensitive");
        check(run(conn, {"PING", "hello"}) == "$5\r\nhello\r\n", "PING with arg echoes it as bulk string");
        check(run(conn, {"ECHO", "hi"}) == "$2\r\nhi\r\n", "ECHO replies with bulk string");
        check(run(conn, {"ECHO"}) == "-ERR wrong number of arguments for 'echo' command\r\n",
              "ECHO with no args is a wrong-arity error");
    }

    void test_set_get_basic()
    {
        ClientConnection conn;
        check(run(conn, {"SET", "k1", "v1"}) == "+OK\r\n", "SET replies +OK");
        check(run(conn, {"GET", "k1"}) == "$2\r\nv1\r\n", "GET returns the value just set");
        check(run(conn, {"GET", "missing_key_xyz"}) == "$-1\r\n", "GET on a missing key returns null bulk");
        check(run(conn, {"SET", "k1"}) == "-ERR wrong number of arguments for 'set' command\r\n",
              "SET with too few args is a wrong-arity error");
        check(run(conn, {"GET", "k1", "extra"}) == "-ERR wrong number of arguments for 'get' command\r\n",
              "GET with too many args is a wrong-arity error");
    }

    void test_set_nx_xx()
    {
        ClientConnection conn;
        run(conn, {"DEL", "nxkey"});
        check(run(conn, {"SET", "nxkey", "first", "NX"}) == "+OK\r\n", "SET NX succeeds on a missing key");
        check(run(conn, {"SET", "nxkey", "second", "NX"}) == "$-1\r\n",
              "SET NX fails (null reply) when the key already exists");
        check(run(conn, {"GET", "nxkey"}) == "$5\r\nfirst\r\n", "value unchanged after a failed SET NX");

        run(conn, {"DEL", "xxkey"});
        check(run(conn, {"SET", "xxkey", "v", "XX"}) == "$-1\r\n",
              "SET XX fails (null reply) when the key does not exist");
        check(run(conn, {"GET", "xxkey"}) == "$-1\r\n", "key not created by a failed SET XX");
        run(conn, {"SET", "xxkey", "v1"});
        check(run(conn, {"SET", "xxkey", "v2", "XX"}) == "+OK\r\n", "SET XX succeeds when the key exists");
        check(run(conn, {"GET", "xxkey"}) == "$2\r\nv2\r\n", "value updated after successful SET XX");

        check(run(conn, {"SET", "bothkey", "v", "NX", "XX"}) == "-ERR syntax error\r\n",
              "SET with both NX and XX is a syntax error");
    }

    void test_ttl_and_expiry()
    {
        ClientConnection conn;
        check(run(conn, {"SET", "ttlkey", "v", "EX", "1"}) == "+OK\r\n", "SET EX 1 succeeds");
        check(run(conn, {"TTL", "ttlkey"}) == ":1\r\n", "TTL immediately after SET EX 1 reports 1");
        check(run(conn, {"GET", "ttlkey"}) == "$1\r\nv\r\n", "key is readable before expiry");

        std::this_thread::sleep_for(std::chrono::milliseconds(1200));

        check(run(conn, {"GET", "ttlkey"}) == "$-1\r\n", "key returns null after TTL expiry (lazy on access)");
        check(run(conn, {"EXISTS", "ttlkey"}) == ":0\r\n", "EXISTS reports 0 for an expired key");
        check(run(conn, {"TTL", "ttlkey"}) == ":-2\r\n", "TTL reports -2 for a key that no longer exists");
    }

    void test_no_ttl_key_never_expires()
    {
        ClientConnection conn;
        check(run(conn, {"SET", "permkey", "v"}) == "+OK\r\n", "SET with no TTL succeeds");
        check(run(conn, {"TTL", "permkey"}) == ":-1\r\n", "TTL reports -1 for a key with no expiry");

        std::this_thread::sleep_for(std::chrono::milliseconds(1200));

        check(run(conn, {"GET", "permkey"}) == "$1\r\nv\r\n",
              "key with no TTL still present after the same wait that expires a TTL'd key");
        check(run(conn, {"TTL", "permkey"}) == ":-1\r\n", "TTL still reports -1 after the wait");
    }

    void test_expire_command()
    {
        ClientConnection conn;
        run(conn, {"SET", "ekey", "v"});
        check(run(conn, {"EXPIRE", "ekey", "10"}) == ":1\r\n", "EXPIRE on an existing key returns 1");
        check(run(conn, {"EXPIRE", "nosuchkey_abc", "10"}) == ":0\r\n", "EXPIRE on a missing key returns 0");
        check(run(conn, {"EXPIRE", "ekey", "notanumber"}) == "-ERR value is not an integer or out of range\r\n",
              "EXPIRE with a non-integer seconds arg is an error");
    }

    void test_incr_decr()
    {
        ClientConnection conn;
        run(conn, {"DEL", "counter"});
        check(run(conn, {"INCR", "counter"}) == ":1\r\n", "INCR on a missing key starts at 1");
        check(run(conn, {"INCR", "counter"}) == ":2\r\n", "INCR increments an existing counter");
        check(run(conn, {"DECR", "counter"}) == ":1\r\n", "DECR decrements the counter");
        run(conn, {"SET", "notanumber", "abc"});
        check(run(conn, {"INCR", "notanumber"}) == "-ERR value is not an integer or out of range\r\n",
              "INCR on a non-integer value is an error");

        run(conn, {"SET", "ttl_counter", "5", "EX", "100"});
        run(conn, {"INCR", "ttl_counter"});
        check(run(conn, {"TTL", "ttl_counter"}) != ":-1\r\n", "INCR preserves an existing TTL rather than clearing it");
    }

    void test_append_strlen()
    {
        ClientConnection conn;
        run(conn, {"DEL", "s"});
        check(run(conn, {"APPEND", "s", "Hello"}) == ":5\r\n", "APPEND to a missing key creates it");
        check(run(conn, {"APPEND", "s", " World"}) == ":11\r\n", "APPEND extends an existing value");
        check(run(conn, {"STRLEN", "s"}) == ":11\r\n", "STRLEN matches the appended length");
        check(run(conn, {"STRLEN", "nosuchkey_def"}) == ":0\r\n", "STRLEN on a missing key is 0");
    }

    void test_del_exists()
    {
        ClientConnection conn;
        run(conn, {"SET", "d1", "v"});
        run(conn, {"SET", "d2", "v"});
        check(run(conn, {"EXISTS", "d1", "d2", "nosuchkey_ghi"}) == ":2\r\n", "EXISTS counts only present keys");
        check(run(conn, {"DEL", "d1", "d2", "nosuchkey_ghi"}) == ":2\r\n", "DEL returns count actually removed");
        check(run(conn, {"EXISTS", "d1", "d2"}) == ":0\r\n", "deleted keys no longer exist");
    }

    void test_unknown_command()
    {
        ClientConnection conn;
        check(run(conn, {"NOTACOMMAND"}).rfind("-ERR unknown command", 0) == 0,
              "unrecognized command returns an ERR reply");
    }

} // namespace

int main()
{
    test_ping_echo();
    test_set_get_basic();
    test_set_nx_xx();
    test_ttl_and_expiry();
    test_no_ttl_key_never_expires();
    test_expire_command();
    test_incr_decr();
    test_append_strlen();
    test_del_exists();
    test_unknown_command();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}