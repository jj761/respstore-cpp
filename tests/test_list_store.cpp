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

    void test_lpush_rpush_basic()
    {
        ClientConnection conn;
        check(run(conn, {"LPUSH", "l1", "a"}) == ":1\r\n", "LPUSH on a new key returns length 1");
        check(run(conn, {"LPUSH", "l1", "b"}) == ":2\r\n", "LPUSH on an existing key returns new length");
        check(run(conn, {"RPUSH", "l1", "c"}) == ":3\r\n", "RPUSH on an existing key returns new length");
        // l1 is now: b a c (b pushed last to the left, a before it, c appended right)
        check(run(conn, {"LRANGE", "l1", "0", "-1"}) == "*3\r\n$1\r\nb\r\n$1\r\na\r\n$1\r\nc\r\n",
              "list order after LPUSH a, LPUSH b, RPUSH c is b,a,c");
    }

    void test_lpush_rpush_multi_value_order()
    {
        ClientConnection conn;
        // LPUSH key x y z -- per real Redis, each value pushed in sequence,
        // so z ends up as the new head: order is z y x
        check(run(conn, {"LPUSH", "l2", "x", "y", "z"}) == ":3\r\n", "LPUSH with 3 values returns length 3");
        check(run(conn, {"LRANGE", "l2", "0", "-1"}) == "*3\r\n$1\r\nz\r\n$1\r\ny\r\n$1\r\nx\r\n",
              "multi-value LPUSH x y z results in order z,y,x (last value becomes head)");

        // RPUSH key x y z -- last value ends up as new tail: order is x y z
        check(run(conn, {"RPUSH", "l3", "x", "y", "z"}) == ":3\r\n", "RPUSH with 3 values returns length 3");
        check(run(conn, {"LRANGE", "l3", "0", "-1"}) == "*3\r\n$1\r\nx\r\n$1\r\ny\r\n$1\r\nz\r\n",
              "multi-value RPUSH x y z results in order x,y,z (last value becomes tail)");

        check(run(conn, {"LPUSH", "l4"}) == "-ERR wrong number of arguments for 'lpush' command\r\n",
              "LPUSH with no values is a wrong-arity error");
        check(run(conn, {"RPUSH", "l4"}) == "-ERR wrong number of arguments for 'rpush' command\r\n",
              "RPUSH with no values is a wrong-arity error");
    }

    void test_lpop_rpop_no_count()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "l5", "a", "b", "c"}); // l5: a b c

        check(run(conn, {"LPOP", "l5"}) == "$1\r\na\r\n", "LPOP with no count pops and returns head as bulk string");
        check(run(conn, {"RPOP", "l5"}) == "$1\r\nc\r\n", "RPOP with no count pops and returns tail as bulk string");
        check(run(conn, {"LLEN", "l5"}) == ":1\r\n", "one element remains after one LPOP and one RPOP");

        check(run(conn, {"LPOP", "nosuchlist"}) == "$-1\r\n",
              "LPOP with no count on a missing key returns null bulk");
        check(run(conn, {"RPOP", "nosuchlist"}) == "$-1\r\n",
              "RPOP with no count on a missing key returns null bulk");
    }

    void test_lpop_rpop_with_count()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "l6", "a", "b", "c", "d", "e"}); // l6: a b c d e

        check(run(conn, {"LPOP", "l6", "2"}) == "*2\r\n$1\r\na\r\n$1\r\nb\r\n",
              "LPOP with count 2 returns the first two elements head-first");
        check(run(conn, {"LLEN", "l6"}) == ":3\r\n", "3 elements remain after LPOP count 2");

        check(run(conn, {"RPOP", "l6", "2"}) == "*2\r\n$1\r\ne\r\n$1\r\nd\r\n",
              "RPOP with count 2 returns the last two elements tail-first");
        check(run(conn, {"LLEN", "l6"}) == ":1\r\n", "1 element remains after LPOP count 2 and RPOP count 2");

        // Requesting more than available: should return only what's there, not pad or error
        check(run(conn, {"LPOP", "l6", "10"}) == "*1\r\n$1\r\nc\r\n",
              "LPOP with count greater than list length returns only the available elements");
        check(run(conn, {"LLEN", "l6"}) == ":0\r\n", "list is fully drained after popping all remaining elements");

        // Key now fully erased (last element popped) -- count form on missing key -> null array
        check(run(conn, {"LPOP", "l6", "5"}) == "*-1\r\n",
              "LPOP with a count on an now-erased key returns a null array, not an empty array");
        check(run(conn, {"RPOP", "l6", "5"}) == "*-1\r\n",
              "RPOP with a count on a missing key returns a null array");
    }

    void test_pop_count_zero()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "l7", "a", "b"});
        check(run(conn, {"LPOP", "l7", "0"}) == "*0\r\n",
              "LPOP with count 0 on an existing key returns an empty array, not null");
        check(run(conn, {"LLEN", "l7"}) == ":2\r\n", "list is untouched by a count-0 LPOP");
        check(run(conn, {"RPOP", "l7", "0"}) == "*0\r\n",
              "RPOP with count 0 on an existing key returns an empty array, not null");
        check(run(conn, {"LLEN", "l7"}) == ":2\r\n", "list is untouched by a count-0 RPOP");
    }

    void test_pop_negative_count_is_error()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "l8", "a"});
        check(run(conn, {"LPOP", "l8", "-1"}) == "-ERR value is out of range, must be positive\r\n",
              "LPOP with a negative count is a range error");
        check(run(conn, {"RPOP", "l8", "-5"}) == "-ERR value is out of range, must be positive\r\n",
              "RPOP with a negative count is a range error");
        check(run(conn, {"LLEN", "l8"}) == ":1\r\n", "list is untouched after a rejected negative-count LPOP/RPOP");
    }

    void test_pop_non_integer_count()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "l9", "a"});
        check(run(conn, {"LPOP", "l9", "notanumber"}) == "-ERR value is not an integer or out of range\r\n",
              "LPOP with a non-integer count is an error");
    }

    void test_lrange_negative_indices()
    {
        ClientConnection conn;
        run(conn, {"RPUSH", "lr", "a", "b", "c", "d", "e"}); // lr: a b c d e (indices 0..4)

        check(run(conn, {"LRANGE", "lr", "0", "-1"}) == "*5\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n$1\r\nd\r\n$1\r\ne\r\n",
              "LRANGE 0 -1 returns the full list");
        check(run(conn, {"LRANGE", "lr", "-2", "-1"}) == "*2\r\n$1\r\nd\r\n$1\r\ne\r\n",
              "LRANGE -2 -1 returns the last two elements");
        check(run(conn, {"LRANGE", "lr", "1", "3"}) == "*3\r\n$1\r\nb\r\n$1\r\nc\r\n$1\r\nd\r\n",
              "LRANGE 1 3 returns a positive-index middle slice inclusive of both ends");
        check(run(conn, {"LRANGE", "lr", "-100", "100"}) == "*5\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n$1\r\nd\r\n$1\r\ne\r\n",
              "LRANGE with wildly out-of-range indices clamps to the full list");
        check(run(conn, {"LRANGE", "lr", "3", "1"}) == "*0\r\n",
              "LRANGE with start after stop returns an empty array");
        check(run(conn, {"LRANGE", "lr", "10", "20"}) == "*0\r\n",
              "LRANGE entirely past the end of the list returns an empty array");
        check(run(conn, {"LRANGE", "lr", "-100", "-6"}) == "*0\r\n",
              "LRANGE where the translated stop still lands before index 0 returns an empty array");
    }

    void test_lrange_missing_key()
    {
        ClientConnection conn;
        check(run(conn, {"LRANGE", "nosuchlist", "0", "-1"}) == "*0\r\n",
              "LRANGE on a missing key returns an empty array, not an error");
        check(run(conn, {"LRANGE", "nosuchlist", "0", "-1", "extra"}) ==
                  "-ERR wrong number of arguments for 'lrange' command\r\n",
              "LRANGE with wrong arg count is a wrong-arity error");
    }

    void test_llen()
    {
        ClientConnection conn;
        check(run(conn, {"LLEN", "nosuchlist"}) == ":0\r\n", "LLEN on a missing key returns 0");
        run(conn, {"RPUSH", "lc", "a", "b", "c"});
        check(run(conn, {"LLEN", "lc"}) == ":3\r\n", "LLEN reflects the current list length");
    }

    void test_string_and_hash_commands_unaffected()
    {
        // Regression check: Phase 4 list additions must not disturb Phase 2
        // string commands or the Phase 4 hash commands, since all three
        // share command_dispatch.cpp.
        ClientConnection conn;
        check(run(conn, {"SET", "sk", "sv"}) == "+OK\r\n", "SET still works after list command additions");
        check(run(conn, {"GET", "sk"}) == "$2\r\nsv\r\n", "GET still works after list command additions");
        check(run(conn, {"HSET", "hk", "f", "v"}) == ":1\r\n", "HSET still works after list command additions");
        check(run(conn, {"HGET", "hk", "f"}) == "$1\r\nv\r\n", "HGET still works after list command additions");
    }

} // namespace

int main()
{
    test_lpush_rpush_basic();
    test_lpush_rpush_multi_value_order();
    test_lpop_rpop_no_count();
    test_lpop_rpop_with_count();
    test_pop_count_zero();
    test_pop_negative_count_is_error();
    test_pop_non_integer_count();
    test_lrange_negative_indices();
    test_lrange_missing_key();
    test_llen();
    test_string_and_hash_commands_unaffected();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}