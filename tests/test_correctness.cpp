// WP3 regression tests: one block per finding from the handover's bug list,
// using the exact reproduction values recorded there. Expected values are
// what real Redis 7 returns for the same commands.

#include "test_util.h"
#include "command_dispatch.h"
#include "resp_parser.h"

#include <chrono>
#include <cstdio>
#include <fstream>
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

    long long as_int(const std::string &reply)
    {
        if (reply.size() < 2 || reply[0] != ':')
            return -999999;
        return std::stoll(reply.substr(1));
    }

    long long now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    // F3: NaN must never reach a sorted set.
    void test_f3_nan()
    {
        ClientConnection c;
        check(run(c, {"ZADD", "z", "nan", "a"}) == "-ERR value is not a valid float\r\n",
              "F3 ZADD with a nan score is rejected");
        check(run(c, {"ZADD", "z", "NaN", "a"}) == "-ERR value is not a valid float\r\n",
              "F3 ZADD with NaN (any case) is rejected");
        check(run(c, {"EXISTS", "z"}) == ":0\r\n", "F3 rejected ZADD creates nothing");

        check(run(c, {"ZADD", "zi", "inf", "a"}) == ":1\r\n", "F3 ZADD with inf is still valid");
        check(run(c, {"ZINCRBY", "zi", "-inf", "a"}) == "-ERR resulting score is not a number (NaN)\r\n",
              "F3 ZINCRBY producing NaN (inf + -inf) is rejected");
        check(run(c, {"ZSCORE", "zi", "a"}) == "$3\r\ninf\r\n", "F3 score unchanged after the rejected ZINCRBY");
        check(run(c, {"ZREM", "zi", "a"}) == ":1\r\n", "F3 ZREM removes the member");
        check(run(c, {"ZRANGE", "zi", "0", "-1"}) == "*0\r\n", "F3 no ghost member remains after ZREM");
        check(run(c, {"ZINCRBY", "zi", "nan", "a"}) == "-ERR value is not a valid float\r\n",
              "F3 ZINCRBY with a nan increment is rejected");
        check(run(c, {"ZADD", "zp", "+inf", "a", "-inf", "b"}) == ":2\r\n", "F3 +inf and -inf are accepted");
        check(run(c, {"ZRANGE", "zp", "0", "-1", "WITHSCORES"}) == "*4\r\n$1\r\nb\r\n$4\r\n-inf\r\n$1\r\na\r\n$3\r\ninf\r\n",
              "F3 infinite scores sort and print like Redis");
    }

    // F4: huge TTLs must be rejected, not wrap around.
    void test_f4_huge_ttl()
    {
        ClientConnection c;
        run(c, {"SET", "k", "v"});
        check(run(c, {"EXPIRE", "k", "9223372036854775807"}) == "-ERR invalid expire time in 'expire' command\r\n",
              "F4 EXPIRE with LLONG_MAX seconds is rejected");
        check(run(c, {"GET", "k"}) == "$1\r\nv\r\n", "F4 key survives the rejected EXPIRE");
        check(run(c, {"EXPIRE", "k", "99999999999"}) == ":1\r\n", "F4 EXPIRE 99999999999 (3,000+ years) is accepted");
        long long ttl = as_int(run(c, {"TTL", "k"}));
        check(ttl >= 99999999998 && ttl <= 99999999999, "F4 TTL reports the real 99999999999 seconds (got " + std::to_string(ttl) + ")");
        check(run(c, {"SET", "k2", "v", "EX", "9223372036854775807"}) == "-ERR invalid expire time in 'set' command\r\n",
              "F4 SET EX LLONG_MAX is rejected");
        check(run(c, {"EXISTS", "k2"}) == ":0\r\n", "F4 rejected SET does not create the key");
        check(run(c, {"SET", "k3", "v", "PX", "9223372036854775807"}) == "-ERR invalid expire time in 'set' command\r\n",
              "F4 SET PX LLONG_MAX is rejected");
        check(run(c, {"SET", "k4", "v", "EX", "0"}) == "-ERR invalid expire time in 'set' command\r\n",
              "F4 SET EX 0 is rejected like Redis");
        check(run(c, {"PEXPIRE", "k", "9223372036854775807"}) == "-ERR invalid expire time in 'pexpire' command\r\n",
              "F4 PEXPIRE overflow is rejected");
    }

    // F5: sub-second precision.
    void test_f5_subsecond()
    {
        ClientConnection c;
        run(c, {"SET", "sub", "v"});
        check(run(c, {"PEXPIREAT", "sub", std::to_string(now_ms() + 900)}) == ":1\r\n",
              "F5 PEXPIREAT 900 ms ahead returns 1");
        check(run(c, {"GET", "sub"}) == "$1\r\nv\r\n", "F5 key with 900 ms left is still readable");
        long long pttl = as_int(run(c, {"PTTL", "sub"}));
        check(pttl > 700 && pttl <= 900, "F5 PTTL reports the remaining milliseconds (got " + std::to_string(pttl) + ")");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        check(run(c, {"GET", "sub"}) == "$-1\r\n", "F5 key is gone after its deadline");

        run(c, {"SET", "px", "v", "PX", "300"});
        check(run(c, {"GET", "px"}) == "$1\r\nv\r\n", "F5 SET PX 300 key is readable immediately");
        pttl = as_int(run(c, {"PTTL", "px"}));
        check(pttl > 100 && pttl <= 300, "F5 PTTL after SET PX 300 is in (100, 300]");

        run(c, {"SET", "past", "v"});
        check(run(c, {"PEXPIREAT", "past", std::to_string(now_ms() - 1000)}) == ":1\r\n",
              "F5 PEXPIREAT in the past returns 1");
        check(run(c, {"EXISTS", "past"}) == ":0\r\n", "F5 PEXPIREAT in the past deletes the key");
        run(c, {"SET", "neg", "v"});
        check(run(c, {"EXPIRE", "neg", "-5"}) == ":1\r\n", "F5 EXPIRE with a negative value returns 1");
        check(run(c, {"EXISTS", "neg"}) == ":0\r\n", "F5 EXPIRE with a negative value deletes the key");
    }

    // PTTL / PERSIST / PEXPIRE / EXPIREAT / SET EXAT|PXAT|KEEPTTL.
    void test_new_ttl_commands()
    {
        ClientConnection c;
        check(run(c, {"PTTL", "nokey"}) == ":-2\r\n", "PTTL on a missing key is -2");
        run(c, {"SET", "p", "v"});
        check(run(c, {"PTTL", "p"}) == ":-1\r\n", "PTTL on a key without TTL is -1");
        check(run(c, {"PEXPIRE", "p", "5000"}) == ":1\r\n", "PEXPIRE sets a TTL");
        long long pttl = as_int(run(c, {"PTTL", "p"}));
        check(pttl > 4900 && pttl <= 5000, "PTTL after PEXPIRE 5000");
        check(run(c, {"PERSIST", "p"}) == ":1\r\n", "PERSIST removes the TTL");
        check(run(c, {"PERSIST", "p"}) == ":0\r\n", "PERSIST on a key without TTL returns 0");
        check(run(c, {"TTL", "p"}) == ":-1\r\n", "TTL is -1 after PERSIST");
        check(run(c, {"EXPIREAT", "p", std::to_string(now_ms() / 1000 + 100)}) == ":1\r\n", "EXPIREAT sets a TTL");
        long long ttl = as_int(run(c, {"TTL", "p"}));
        check(ttl >= 99 && ttl <= 100, "TTL after EXPIREAT now+100");

        run(c, {"SET", "e", "v", "EXAT", std::to_string(now_ms() / 1000 + 50)});
        ttl = as_int(run(c, {"TTL", "e"}));
        check(ttl >= 49 && ttl <= 50, "SET EXAT sets an absolute deadline");
        run(c, {"SET", "e", "v", "PXAT", std::to_string(now_ms() + 20000)});
        ttl = as_int(run(c, {"TTL", "e"}));
        check(ttl >= 19 && ttl <= 20, "SET PXAT sets an absolute deadline");
        run(c, {"SET", "e", "v2", "KEEPTTL"});
        ttl = as_int(run(c, {"TTL", "e"}));
        check(ttl >= 19 && ttl <= 20 && run(c, {"GET", "e"}) == "$2\r\nv2\r\n", "SET KEEPTTL keeps the existing TTL");
        run(c, {"SET", "e", "v3"});
        check(run(c, {"TTL", "e"}) == ":-1\r\n", "plain SET clears the TTL");
        check(run(c, {"SET", "e", "v", "EX", "10", "KEEPTTL"}) == "-ERR syntax error\r\n", "SET EX with KEEPTTL is a syntax error");
    }

    // F14: shortest round-trip score formatting.
    void test_f14_formatting()
    {
        ClientConnection c;
        run(c, {"ZADD", "fz", "0.1", "p", "1e300", "q", "3", "r", "-2.5", "s"});
        check(run(c, {"ZSCORE", "fz", "p"}) == "$3\r\n0.1\r\n", "F14 0.1 prints as 0.1");
        check(run(c, {"ZSCORE", "fz", "q"}) == "$6\r\n1e+300\r\n", "F14 1e300 prints as 1e+300");
        check(run(c, {"ZSCORE", "fz", "r"}) == "$1\r\n3\r\n", "F14 integral scores print without a decimal point");
        check(run(c, {"ZSCORE", "fz", "s"}) == "$4\r\n-2.5\r\n", "F14 negative fractions print exactly");
        check(run(c, {"ZINCRBY", "fz", "0.2", "p"}) == "$19\r\n0.30000000000000004\r\n",
              "F14 0.1 + 0.2 prints its exact shortest form");
        run(c, {"ZADD", "fz", "1e19", "big"});
        check(run(c, {"ZSCORE", "fz", "big"}) == "$5\r\n1e+19\r\n", "F14 1e19 prints without an out-of-range integer cast");
    }

    // F15: TTL rounds to the nearest second like Redis.
    void test_f15_ttl_rounding()
    {
        ClientConnection c;
        run(c, {"SET", "t", "v", "EX", "10"});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(run(c, {"TTL", "t"}) == ":10\r\n", "F15 TTL 0.3 s after EX 10 reports 10 (rounded), not 9");
    }

    // Found by the differential test against real Redis: integers follow
    // Redis's strict rules (no leading zeros, no "+", no "-0").
    void test_strict_integers()
    {
        ClientConnection c;
        run(c, {"SET", "lz", "080"});
        check(run(c, {"INCR", "lz"}) == "-ERR value is not an integer or out of range\r\n",
              "INCR on \"080\" is an error like Redis, not 81");
        run(c, {"SET", "nz", "-0"});
        check(run(c, {"DECR", "nz"}) == "-ERR value is not an integer or out of range\r\n", "DECR on \"-0\" is an error");
        run(c, {"SET", "ok", "-42"});
        check(run(c, {"INCR", "ok"}) == ":-41\r\n", "INCR on a plain negative integer works");
        run(c, {"SET", "e", "v"});
        check(run(c, {"EXPIRE", "e", "+10"}) == "-ERR value is not an integer or out of range\r\n",
              "integer arguments with a '+' sign are rejected");
        check(run(c, {"EXPIRE", "e", "010"}) == "-ERR value is not an integer or out of range\r\n",
              "integer arguments with leading zeros are rejected");
        run(c, {"SET", "max", "9223372036854775807"});
        check(run(c, {"INCR", "max"}) == "-ERR increment or decrement would overflow\r\n", "INCR at LLONG_MAX overflows cleanly");
        run(c, {"SET", "min", "-9223372036854775808"});
        check(run(c, {"DECR", "min"}) == "-ERR increment or decrement would overflow\r\n", "DECR at LLONG_MIN overflows cleanly");
    }

    // F8: sorted-set memory per key.
    long rss_kb()
    {
        std::ifstream in("/proc/self/status");
        std::string line;
        while (std::getline(in, line))
            if (line.rfind("VmRSS:", 0) == 0)
                return std::stol(line.substr(6));
        return -1;
    }

    void test_f8_zset_memory()
    {
#if defined(__SANITIZE_ADDRESS__)
        // ASan pads every allocation with redzones and keeps freed memory in
        // quarantine, so RSS says nothing about the real per-key cost.
        std::printf("[SKIP] F8 memory measurement is meaningless under AddressSanitizer\n");
        return;
#endif
        ClientConnection c;
        long before = rss_kb();
        for (int i = 0; i < 20000; ++i)
            run(c, {"ZADD", "mz" + std::to_string(i), "1", "m"});
        long after = rss_kb();
        double per_key = (after - before) * 1024.0 / 20000.0;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.0f", per_key);
        check(per_key < 600.0, std::string("F8 single-member zset costs under 600 bytes per key (measured ") + buf + ")");
    }
} // namespace

int main()
{
    test_f3_nan();
    test_f4_huge_ttl();
    test_f5_subsecond();
    test_new_ttl_commands();
    test_f14_formatting();
    test_f15_ttl_rounding();
    test_strict_integers();
    test_f8_zset_memory();
    return test_summary();
}
