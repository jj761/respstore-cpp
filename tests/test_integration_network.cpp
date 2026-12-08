// WP1 network write-path tests. All run against the real server binary over
// TCP. Before WP1 the server called send() once per command on a
// non-blocking socket and threw away whatever the kernel did not accept, so
// any reply bigger than the socket send buffer was silently truncated.

#include "test_util.h"

#include <cstdint>
#include <poll.h>

using namespace test_util;

namespace
{
    // FNV-1a, enough to compare a 16 MB payload without printing it.
    uint64_t fnv1a(const std::string &s)
    {
        uint64_t h = 1469598103934665603ULL;
        for (unsigned char c : s)
        {
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h;
    }

    std::string make_value(size_t n, char seed)
    {
        std::string v(n, '\0');
        for (size_t i = 0; i < n; ++i)
            v[i] = static_cast<char>('a' + (static_cast<size_t>(seed) + i * 7) % 26);
        return v;
    }

    // T1: one reply far larger than any socket buffer.
    void test_big_reply(int port)
    {
        RespClient c(port, 10000);
        std::string value = make_value(16 * 1024 * 1024, 1);
        check(c.cmd({"SET", "big", value}).is_ok(), "T1 SET of a 16 MB value succeeds");
        Reply r = c.cmd({"GET", "big"});
        check(r.type == Reply::Type::Bulk && r.str.size() == value.size(),
              "T1 GET returns all 16 MB (got " + std::to_string(r.str.size()) + " bytes)");
        check(r.type == Reply::Type::Bulk && fnv1a(r.str) == fnv1a(value), "T1 16 MB payload content matches");
    }

    // T2: a client that reads slowly still receives the full reply.
    void test_slow_reader(int port)
    {
        RespClient c(port, 10000);
        std::string value = make_value(8 * 1024 * 1024, 2);
        c.cmd({"SET", "slow", value});
        c.send_command({"GET", "slow"});
        std::string header;
        // "$8388608\r\n" is 10 bytes.
        std::string expected_header = "$" + std::to_string(value.size()) + "\r\n";
        bool ok = c.read_exact(expected_header.size(), header) && header == expected_header;
        std::string body;
        size_t remaining = value.size() + 2;
        while (ok && remaining > 0)
        {
            std::string chunk;
            size_t take = std::min<size_t>(64 * 1024, remaining);
            if (!c.read_exact(take, chunk))
            {
                ok = false;
                break;
            }
            body += chunk;
            remaining -= take;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        check(ok && body.size() == value.size() + 2 && body.compare(0, value.size(), value) == 0,
              "T2 slow reader (64 KB at a time) receives the complete 8 MB reply");
    }

    // T3: pipelining many commands in one write.
    void test_pipeline(int port)
    {
        RespClient c(port, 10000);
        std::string batch;
        for (int i = 0; i < 10000; ++i)
            batch += encode_command({"PING"});
        c.send_raw(batch);
        int pongs = 0;
        for (int i = 0; i < 10000; ++i)
        {
            Reply r = c.read_reply();
            if (r.type == Reply::Type::Simple && r.str == "PONG")
                ++pongs;
            else
                break;
        }
        check(pongs == 10000, "T3 10,000 pipelined PINGs get 10,000 PONGs (got " + std::to_string(pongs) + ")");

        std::string value = make_value(100 * 1024, 3);
        c.cmd({"SET", "v100k", value});
        std::string gets;
        for (int i = 0; i < 1000; ++i)
            gets += encode_command({"GET", "v100k"});
        // Send from a helper thread: 1000 GET commands are small, but the
        // replies are ~100 MB, so writing and reading must overlap.
        std::thread writer([&]()
                           { c.send_raw(gets); });
        int good = 0;
        for (int i = 0; i < 1000; ++i)
        {
            Reply r = c.read_reply();
            if (r.type == Reply::Type::Bulk && r.str.size() == value.size())
                ++good;
            else
                break;
        }
        writer.join();
        check(good == 1000, "T3 1,000 pipelined GETs of 100 KB values all arrive intact (got " +
                                std::to_string(good) + ")");
    }

    // T4: clients that vanish (RST) with lots of output queued.
    void test_abrupt_disconnects(int port, ServerProcess &server)
    {
        {
            RespClient setup(port);
            setup.cmd({"SET", "dc", make_value(1024 * 1024, 4)});
        }
        std::string gets;
        for (int i = 0; i < 20; ++i)
            gets += encode_command({"GET", "dc"});
        for (int i = 0; i < 50; ++i)
        {
            int fd = connect_to(port);
            if (fd < 0)
                continue;
            ::send(fd, gets.data(), gets.size(), MSG_NOSIGNAL);
            linger lg{1, 0}; // close() sends RST instead of FIN
            ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            ::close(fd);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(server.alive(), "T4 server survives 50 abrupt disconnects with pending output");
        RespClient c(port);
        check(c.cmd({"PING"}).type == Reply::Type::Simple, "T4 server still answers PING afterwards");
    }

    // T5: one client with a huge unread reply must not stall others.
    void test_isolation(int port)
    {
        RespClient hog(port);
        std::string value = make_value(32 * 1024 * 1024, 5);
        hog.cmd({"SET", "hog", value});
        hog.send_command({"GET", "hog"}); // not read yet

        // Building a 32 MB reply takes the (single) server thread a while;
        // that is the cost of the hog's own command, not a fairness issue.
        // Wait until the reply has started flowing, which means it is now
        // parked in the hog's output buffer, then measure other clients.
        pollfd pfd{hog.fd(), POLLIN, 0};
        check(::poll(&pfd, 1, 5000) == 1, "T5 the stuck reply has started arriving");

        RespClient other(port);
        long long worst_ms = 0;
        bool all_pong = true;
        for (int i = 0; i < 10; ++i)
        {
            auto t0 = std::chrono::steady_clock::now();
            Reply r = other.cmd({"PING"});
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            all_pong = all_pong && r.type == Reply::Type::Simple;
            worst_ms = std::max<long long>(worst_ms, ms);
        }
        check(all_pong && worst_ms < 100,
              "T5 another client's PINGs are answered promptly while one reply is stuck (worst " +
                  std::to_string(worst_ms) + " ms)");
        // The hog can still drain its reply afterwards.
        Reply big = hog.read_reply();
        check(big.type == Reply::Type::Bulk && big.str.size() == value.size(),
              "T5 the stalled client still receives its full 32 MB reply once it reads (" +
                  (big.type == Reply::Type::Bulk ? std::to_string(big.str.size()) + " bytes" : big.describe()) + ")");
    }

    // Graceful shutdown on SIGTERM.
    void test_sigterm(ServerProcess &server)
    {
        bool exited = server.terminate(5000);
        check(exited, "SIGTERM makes the server exit on its own");
        check(exited && server.exit_code() == 0, "SIGTERM exit code is 0 (got " + std::to_string(server.exit_code()) + ")");
    }
} // namespace

int main()
{
    // A peer reset while we write must not kill the test process either.
    std::signal(SIGPIPE, SIG_IGN);

    TempDir dir;
    int port = find_free_port();
    // These tests are about the network path, not the disk. With the
    // default fsync on every write, the 32 MB SET in T5 spends 1 to 4 s in
    // fdatasync on a slow disk (measured on WSL2), which can exceed the
    // client timeout and makes T5 measure the disk instead of fairness.
    ServerProcess server(dir.path(), port, {"--appendfsync", "no"});
    if (!server.start())
    {
        check(false, "server starts");
        return test_summary();
    }

    test_big_reply(port);
    test_slow_reader(port);
    test_pipeline(port);
    test_abrupt_disconnects(port, server);
    test_isolation(port);
    test_sigterm(server);

    return test_summary();
}
