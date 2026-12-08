// WP6 operability tests against the real binary: inline commands (telnet /
// nc style), QUIT, --maxclients, --bind, active expiry, and a smoke run of
// the real redis-cli and redis-benchmark when they are installed.

#include "test_util.h"

#include <cstdio>
#include <cstdlib>
#include <poll.h>

using namespace test_util;

namespace
{
    // Sends raw bytes and returns everything the server sends back until it
    // goes quiet for `quiet_ms` or closes the connection.
    std::string raw_exchange(int port, const std::string &bytes, int quiet_ms = 300, bool *closed = nullptr)
    {
        int fd = connect_to(port);
        if (fd < 0)
            return "(connect failed)";
        ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        std::string out;
        if (closed)
            *closed = false;
        while (true)
        {
            pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, quiet_ms) <= 0)
                break;
            char buf[4096];
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
            {
                if (closed)
                    *closed = true;
                break;
            }
            out.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return out;
    }

    std::string run_shell(const std::string &cmd, int *status = nullptr)
    {
        std::string out;
        FILE *p = ::popen(cmd.c_str(), "r");
        if (p == nullptr)
            return out;
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0)
            out.append(buf, n);
        int st = ::pclose(p);
        if (status)
            *status = st;
        return out;
    }

    bool have_tool(const char *name)
    {
        return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
    }

    void test_inline_commands(int port)
    {
        check(raw_exchange(port, "PING\r\n") == "+PONG\r\n", "O1 inline PING");
        check(raw_exchange(port, "PING\n") == "+PONG\r\n", "O1 inline command ended by a bare LF");
        check(raw_exchange(port, "SET greeting \"hello world\"\r\nGET greeting\r\n") ==
                  "+OK\r\n$11\r\nhello world\r\n",
              "O1 inline commands with a quoted argument");
        check(raw_exchange(port, "\r\n\r\nECHO 'single quoted'\r\n") == "$13\r\nsingle quoted\r\n",
              "O1 empty inline lines are ignored; single quotes work");
        check(raw_exchange(port, "SET k \"a\\tb\\n\"\r\nSTRLEN k\r\n") == "+OK\r\n:4\r\n",
              "O1 escapes inside double quotes");
        check(raw_exchange(port, "PING\r\n*1\r\n$4\r\nPING\r\n") == "+PONG\r\n+PONG\r\n",
              "O1 inline and RESP commands can be mixed on one connection");
        bool closed = false;
        std::string r = raw_exchange(port, "SET k \"unterminated\r\n", 500, &closed);
        check(r == "-ERR Protocol error: unbalanced quotes in request\r\n" && closed,
              "O1 unbalanced quotes -> protocol error and close (" + r + ")");
        closed = false;
        r = raw_exchange(port, std::string(70 * 1024, 'a'), 500, &closed);
        check(r == "-ERR Protocol error: too big inline request\r\n" && closed,
              "O1 an inline request over 64 KB without a newline is refused");
    }

    void test_quit(int port)
    {
        bool closed = false;
        std::string r = raw_exchange(port, "*1\r\n$4\r\nQUIT\r\n*1\r\n$4\r\nPING\r\n", 1000, &closed);
        check(r == "+OK\r\n" && closed, "O2 QUIT replies +OK, then the server closes (later commands are ignored)");
    }

    void test_maxclients()
    {
        TempDir dir;
        ServerProcess server(dir.path(), find_free_port(), {"--maxclients", "2"});
        check(server.start(), "O3 server starts with --maxclients 2");
        // The start() probe connection may still be counted for a moment.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        RespClient a(server.port()), b(server.port());
        check(a.cmd({"PING"}).type == Reply::Type::Simple && b.cmd({"PING"}).type == Reply::Type::Simple,
              "O3 two clients are served");
        bool closed = false;
        std::string r = raw_exchange(server.port(), "*1\r\n$4\r\nPING\r\n", 1000, &closed);
        check(r == "-ERR max number of clients reached\r\n" && closed, "O3 a third client is refused (" + r + ")");
        a.close();
        bool ok = wait_until([&]()
                             {
            RespClient c(server.port(), 500);
            return c.cmd({"PING"}).type == Reply::Type::Simple; },
                             3000);
        check(ok, "O3 a slot frees up once a client leaves");
    }

    void test_bind()
    {
        {
            TempDir dir;
            ServerProcess server(dir.path(), find_free_port());
            check(server.start(), "O4 server starts with the default bind");
            RespClient c(server.port());
            check(c.cmd({"CONFIG", "GET", "bind"}).strings() == std::vector<std::string>({"bind", "127.0.0.1"}),
                  "O4 default bind is 127.0.0.1 (loopback only)");
        }
        {
            TempDir dir;
            ServerProcess server(dir.path(), find_free_port(), {"--bind", "0.0.0.0"});
            check(server.start(), "O4 --bind 0.0.0.0 starts");
            RespClient c(server.port());
            check(c.cmd({"CONFIG", "GET", "bind"}).strings() == std::vector<std::string>({"bind", "0.0.0.0"}),
                  "O4 CONFIG GET bind reports the address");
        }
        {
            TempDir dir;
            ServerProcess server(dir.path(), find_free_port(), {"--bind", "not-an-address"});
            server.start(2000);
            check(server.wait_exit() && server.exit_code() != 0, "O4 an invalid --bind address is refused at startup");
            check(server.log().find("invalid --bind") != std::string::npos, "O4 with a clear message");
        }
    }

    // Keys with a TTL that nobody reads again must still be reclaimed.
    void test_active_expiry()
    {
        TempDir dir;
        ServerProcess server(dir.path(), find_free_port(), {"--appendfsync", "no"});
        check(server.start(), "O5 server starts");
        RespClient c(server.port());
        for (int i = 0; i < 2000; ++i)
            c.send_command({"SET", "tmp:" + std::to_string(i), "x", "PX", "100"});
        for (int i = 0; i < 2000; ++i)
            c.read_reply();
        for (int i = 0; i < 10; ++i)
            c.cmd({"SET", "keep:" + std::to_string(i), "y"});
        bool reclaimed = wait_until([&]()
                                    { return c.cmd({"DBSIZE"}).is_int(10); },
                                    3000);
        check(reclaimed, "O5 2000 expired keys are evicted without being accessed (DBSIZE " +
                             c.cmd({"DBSIZE"}).describe() + ")");
        Reply info = c.cmd({"INFO", "stats"});
        check(info.str.find("expired_keys:2000") != std::string::npos, "O5 INFO stats counts them");
    }

    void test_redis_cli(int port)
    {
        if (!have_tool("redis-cli"))
        {
            std::printf("[SKIP] redis-cli not installed\n");
            return;
        }
        std::string p = std::to_string(port);
        std::string out = run_shell("printf 'SET cli:a 1\\nINCRBY cli:a 41\\nGET cli:a\\nHSET cli:h f v\\nHGETALL cli:h\\n"
                                    "DBSIZE\\nSELECT 0\\nPING\\n' | redis-cli -p " +
                                    p + " 2>&1");
        check(out.find("42") != std::string::npos && out.find("ERR") == std::string::npos &&
                  out.find("PONG") != std::string::npos,
              "O6 a redis-cli session works end to end:\n" + out);
        int status = 0;
        std::string info = run_shell("redis-cli -p " + p + " INFO replication 2>&1", &status);
        check(status == 0 && info.find("role:master") != std::string::npos, "O6 redis-cli INFO replication");
    }

    void test_redis_benchmark(int port)
    {
        if (!have_tool("redis-benchmark"))
        {
            std::printf("[SKIP] redis-benchmark not installed\n");
            return;
        }
        int status = 0;
        std::string out = run_shell("timeout 120 redis-benchmark -p " + std::to_string(port) +
                                        " -n 2000 -c 5 -t set,get,incr,lpush,zadd -q 2>&1",
                                    &status);
        bool all = true;
        for (const char *t : {"SET:", "GET:", "INCR:", "LPUSH:", "ZADD:"})
            all = all && out.find(t) != std::string::npos;
        check(status == 0 && all && out.find("ERR") == std::string::npos,
              "O7 redis-benchmark completes SET/GET/INCR/LPUSH/ZADD:\n" + out);
    }
} // namespace

int main()
{
    TempDir dir;
    ServerProcess server(dir.path(), find_free_port(), {"--appendfsync", "no"});
    if (!server.start())
    {
        std::printf("server failed to start\n%s\n", server.log().c_str());
        return 1;
    }
    test_inline_commands(server.port());
    test_quit(server.port());
    test_redis_cli(server.port());
    test_redis_benchmark(server.port());
    test_maxclients();
    test_bind();
    test_active_expiry();
    return test_summary();
}
