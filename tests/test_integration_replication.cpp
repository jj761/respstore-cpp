// WP5 replication tests (R1 to R8 and R10 from the handover). Every test runs
// two real server processes on their own ports and temp directories and
// polls (up to a few seconds) for the follower to converge.

#include "test_util.h"

#include <cstdlib>
#include <map>
#include <memory>

using namespace test_util;

namespace
{
    constexpr int kConvergeMs = 5000;

    // A canonical, comparable dump of one key: its type plus its full value.
    // TTLs are compared separately (they tick).
    std::string dump_key(RespClient &c, const std::string &key)
    {
        Reply t = c.cmd({"TYPE", key});
        if (t.type != Reply::Type::Simple)
            return "?" + t.describe();
        std::string out = t.str + ":";
        if (t.str == "string")
            out += c.cmd({"GET", key}).describe();
        else if (t.str == "hash")
        {
            std::vector<std::string> kv = c.cmd({"HGETALL", key}).strings();
            std::map<std::string, std::string> m;
            for (size_t i = 0; i + 1 < kv.size(); i += 2)
                m[kv[i]] = kv[i + 1];
            for (const auto &p : m)
                out += p.first + "=" + p.second + ",";
        }
        else if (t.str == "list")
            out += c.cmd({"LRANGE", key, "0", "-1"}).describe();
        else if (t.str == "zset")
            out += c.cmd({"ZRANGE", key, "0", "-1", "WITHSCORES"}).describe();
        return out;
    }

    std::string dump(RespClient &c, const std::vector<std::string> &keys)
    {
        std::string out;
        for (const auto &k : keys)
            out += k + "->" + dump_key(c, k) + "\n";
        return out;
    }

    bool converged(int leader_port, int follower_port, const std::vector<std::string> &keys,
                   int timeout_ms = kConvergeMs)
    {
        return wait_until([&]()
                          {
            RespClient l(leader_port, 1000), f(follower_port, 1000);
            if (!l.connected() || !f.connected())
                return false;
            return dump(l, keys) == dump(f, keys); },
                          timeout_ms);
    }

    std::string info_field(RespClient &c, const std::string &section, const std::string &field)
    {
        Reply r = c.cmd({"INFO", section});
        if (r.type != Reply::Type::Bulk)
            return "";
        std::string needle = field + ":";
        size_t p = r.str.find(needle);
        if (p == std::string::npos)
            return "";
        size_t e = r.str.find("\r\n", p);
        return r.str.substr(p + needle.size(), e - p - needle.size());
    }

    bool link_up(int follower_port, int timeout_ms = kConvergeMs)
    {
        return wait_until([&]()
                          {
            RespClient f(follower_port, 1000);
            return f.connected() && info_field(f, "replication", "master_link_status") == "up"; },
                          timeout_ms);
    }

    std::vector<std::string> replicaof_args(int leader_port)
    {
        return {"--replicaof", "127.0.0.1", std::to_string(leader_port)};
    }

    // R1: a follower attached with REPLICAOF receives writes of all four
    // types made on the leader afterwards.
    void test_r1_basic()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        ServerProcess follower(fd.path(), find_free_port());
        check(leader.start() && follower.start(), "R1: both servers start");

        RespClient f(follower.port());
        check(f.cmd({"REPLICAOF", "127.0.0.1", std::to_string(leader.port())}).is_ok(),
              "R1: REPLICAOF host port replies +OK");
        check(link_up(follower.port()), "R1: link comes up");

        RespClient l(leader.port());
        l.cmd({"SET", "s", "hello"});
        l.cmd({"HSET", "h", "f1", "v1", "f2", "v2"});
        l.cmd({"RPUSH", "l", "a", "b", "c"});
        l.cmd({"ZADD", "z", "1.5", "m1", "-2", "m2"});
        l.cmd({"INCR", "n"});
        l.cmd({"LPOP", "l"});
        l.cmd({"DEL", "s"});
        std::vector<std::string> keys = {"s", "h", "l", "z", "n"};
        check(converged(leader.port(), follower.port(), keys), "R1: all four types replicate");

        RespClient f2(follower.port());
        check(f2.cmd({"LRANGE", "l", "0", "-1"}).strings() == std::vector<std::string>({"b", "c"}),
              "R1: list on the follower is [b c]");
        check(f2.cmd({"EXISTS", "s"}).is_int(0), "R1: DEL replicated");
    }

    // R2: data present before the follower attaches arrives through the
    // full sync snapshot, TTLs included.
    void test_r2_initial_sync()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R2: leader starts");
        RespClient l(leader.port());
        std::vector<std::string> keys;
        for (int i = 0; i < 200; ++i)
        {
            std::string n = std::to_string(i);
            switch (i % 4)
            {
            case 0:
                l.cmd({"SET", "k" + n, "v" + n});
                break;
            case 1:
                l.cmd({"HSET", "k" + n, "a", n, "b", "x"});
                break;
            case 2:
                l.cmd({"RPUSH", "k" + n, n, "y", "z"});
                break;
            case 3:
                l.cmd({"ZADD", "k" + n, n, "m", "0.25", "q"});
                break;
            }
            if (i % 10 == 0)
                l.cmd({"EXPIRE", "k" + n, "1000"});
            keys.push_back("k" + n);
        }

        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(leader.port()));
        check(follower.start(), "R2: follower starts with --replicaof");
        check(link_up(follower.port()), "R2: link comes up");
        check(converged(leader.port(), follower.port(), keys), "R2: every key matches after the full sync");

        // The preload runs with an fsync per write, so seconds may pass
        // before this point: compare with the leader's TTL right now.
        RespClient f(follower.port());
        Reply lttl = l.cmd({"TTL", "k10"});
        Reply ttl = f.cmd({"TTL", "k10"});
        check(ttl.type == Reply::Type::Integer && lttl.type == Reply::Type::Integer && ttl.integer > 900 &&
                  std::llabs(ttl.integer - lttl.integer) <= 1,
              "R2: TTL carried over (leader " + lttl.describe() + ", follower " + ttl.describe() + ")");
        check(f.cmd({"TTL", "k11"}).is_int(-1), "R2: key without TTL has none on the follower");
    }

    // R3: the follower refuses writes from ordinary clients but serves reads.
    void test_r3_read_only()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R3: leader starts");
        RespClient l(leader.port());
        l.cmd({"SET", "a", "1"});
        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(leader.port()));
        check(follower.start() && link_up(follower.port()), "R3: follower linked");

        RespClient f(follower.port());
        Reply w = f.cmd({"SET", "a", "2"});
        check(w.is_error() && w.str.rfind("READONLY", 0) == 0, "R3: SET on follower -> READONLY (" + w.describe() + ")");
        Reply w2 = f.cmd({"LPUSH", "q", "x"});
        check(w2.is_error() && w2.str.rfind("READONLY", 0) == 0, "R3: LPUSH on follower -> READONLY");
        check(wait_until([&]()
                         { return f.cmd({"GET", "a"}).is_bulk("1"); },
                         kConvergeMs),
              "R3: reads work on the follower");
        check(f.cmd({"EXISTS", "q"}).is_int(0), "R3: refused write changed nothing");
    }

    // R4: a relative TTL set on the leader arrives as an absolute deadline;
    // the key disappears on both sides.
    void test_r4_ttl()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R4: leader starts");
        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(leader.port()));
        check(follower.start() && link_up(follower.port()), "R4: follower linked");

        RespClient l(leader.port()), f(follower.port());
        l.cmd({"SET", "t", "v", "EX", "2"});
        check(wait_until([&]()
                         { return f.cmd({"EXISTS", "t"}).is_int(1); },
                         kConvergeMs),
              "R4: key reaches the follower");
        Reply ttl = f.cmd({"TTL", "t"});
        check(ttl.type == Reply::Type::Integer && ttl.integer >= 1 && ttl.integer <= 2,
              "R4: follower TTL is about 2 (" + ttl.describe() + ")");
        std::this_thread::sleep_for(std::chrono::milliseconds(2300));
        check(l.cmd({"EXISTS", "t"}).is_int(0), "R4: expired on the leader");
        check(f.cmd({"EXISTS", "t"}).is_int(0), "R4: expired on the follower");
    }

    // R5: the follower is SIGKILLed while the leader keeps writing; after a
    // restart with the same --replicaof it converges again.
    void test_r5_follower_crash()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R5: leader starts");
        int fport = find_free_port();
        auto follower = std::make_unique<ServerProcess>(fd.path(), fport, replicaof_args(leader.port()));
        check(follower->start() && link_up(fport), "R5: follower linked");

        RespClient l(leader.port());
        std::vector<std::string> keys;
        for (int i = 0; i < 300; ++i)
        {
            std::string k = "c" + std::to_string(i % 50);
            l.cmd({"RPUSH", k, std::to_string(i)});
            if (i == 150)
                follower->kill9();
            if (i < 50)
                keys.push_back(k);
        }
        follower = std::make_unique<ServerProcess>(fd.path(), fport, replicaof_args(leader.port()));
        check(follower->start(), "R5: follower restarts in the same directory");
        for (int i = 300; i < 350; ++i)
            l.cmd({"RPUSH", "c" + std::to_string(i % 50), std::to_string(i)});
        check(converged(leader.port(), fport, keys), "R5: follower converges after the crash");
    }

    // R6: the leader is SIGKILLed and restarted on the same port; it recovers
    // from its own AOF and the follower reconnects and converges.
    void test_r6_leader_crash()
    {
        TempDir ld, fd;
        int lport = find_free_port();
        auto leader = std::make_unique<ServerProcess>(ld.path(), lport);
        check(leader->start(), "R6: leader starts");
        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(lport));
        check(follower.start() && link_up(follower.port()), "R6: follower linked");

        std::vector<std::string> keys;
        {
            RespClient l(lport);
            for (int i = 0; i < 100; ++i)
            {
                l.cmd({"SET", "p" + std::to_string(i), std::to_string(i)});
                keys.push_back("p" + std::to_string(i));
            }
        }
        check(converged(lport, follower.port(), keys), "R6: converged before the crash");
        leader->kill9();
        check(wait_until([&]()
                         {
            RespClient f(follower.port(), 1000);
            return info_field(f, "replication", "master_link_status") == "down"; },
                         kConvergeMs),
              "R6: follower notices the link is down");
        {
            RespClient f(follower.port());
            check(f.cmd({"GET", "p7"}).is_bulk("7"), "R6: follower keeps serving reads while the leader is down");
        }

        leader = std::make_unique<ServerProcess>(ld.path(), lport);
        check(leader->start(), "R6: leader restarts on the same port");
        check(link_up(follower.port()), "R6: follower reconnects by itself");
        {
            RespClient l(lport);
            check(l.cmd({"GET", "p99"}).is_bulk("99"), "R6: leader recovered its data from its AOF");
            l.cmd({"SET", "after", "restart"});
            keys.push_back("after");
        }
        check(converged(lport, follower.port(), keys), "R6: follower converges after the leader restart");
    }

    // R7: REPLICAOF NO ONE promotes the follower: it keeps the data and
    // accepts writes.
    void test_r7_promotion()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R7: leader starts");
        RespClient l(leader.port());
        l.cmd({"SET", "keep", "me"});
        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(leader.port()));
        check(follower.start() && link_up(follower.port()), "R7: follower linked");

        RespClient f(follower.port());
        check(wait_until([&]()
                         { return f.cmd({"GET", "keep"}).is_bulk("me"); },
                         kConvergeMs),
              "R7: data synced");
        check(f.cmd({"REPLICAOF", "NO", "ONE"}).is_ok(), "R7: REPLICAOF NO ONE -> +OK");
        check(f.cmd({"SET", "new", "write"}).is_ok(), "R7: promoted server accepts writes");
        check(f.cmd({"GET", "keep"}).is_bulk("me"), "R7: promoted server kept its data");
        l.cmd({"SET", "keep", "changed"});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(f.cmd({"GET", "keep"}).is_bulk("me"), "R7: leader writes no longer arrive");
        Reply role = f.cmd({"ROLE"});
        check(role.type == Reply::Type::Array && !role.elems.empty() && role.elems[0].is_bulk("master"),
              "R7: ROLE reports master after promotion");
    }

    // R8: failed commands and no-op writes are not propagated. Checked on the
    // wire: a raw client performs the replica handshake and reads the stream.
    void test_r8_not_propagated()
    {
        TempDir ld;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R8: leader starts");
        RespClient l(leader.port());
        l.cmd({"SET", "str", "abc"});

        RespClient rep(leader.port());
        check(rep.cmd({"PING"}).type == Reply::Type::Simple, "R8: handshake PING");
        check(rep.cmd({"REPLCONF", "listening-port", "1"}).is_ok(), "R8: REPLCONF listening-port -> +OK");
        rep.send_command({"PSYNC", "?", "-1"});
        std::string line;
        check(rep.read_text_line(line) && line.rfind("+FULLRESYNC ", 0) == 0,
              "R8: PSYNC answers +FULLRESYNC <replid> <offset> (" + line + ")");
        bool got_header = rep.read_text_line(line) && !line.empty() && line[0] == '$';
        check(got_header, "R8: snapshot length header");
        std::string image;
        if (got_header)
            rep.read_exact(std::stoul(line.substr(1)), image);
        check(image.rfind("RESPRDB2", 0) == 0, "R8: payload is a version 2 snapshot");

        check(l.cmd({"INCR", "str"}).is_error(), "R8: INCR on a non-integer fails");
        check(l.cmd({"DEL", "missing"}).is_int(0), "R8: DEL of a missing key is a no-op");
        check(l.cmd({"SET", "str", "x", "NX"}).is_nil(), "R8: SET NX on an existing key is a no-op");
        check(l.cmd({"LPUSH", "str", "x"}).is_error(), "R8: WRONGTYPE fails");
        check(l.cmd({"SET", "marker", "1"}).is_ok(), "R8: a real write");

        // The next non-PING command on the stream must be the real write.
        Reply next;
        do
            next = rep.read_reply();
        while (next.type == Reply::Type::Array && !next.elems.empty() && next.elems[0].is_bulk("PING"));
        check(next.strings().size() >= 2 && next.strings()[0] == "SET" && next.strings()[1] == "marker",
              "R8: only the real write was streamed (" + next.describe() + ")");
    }

    // R10: ROLE and INFO replication on both sides.
    void test_r10_introspection()
    {
        TempDir ld, fd;
        ServerProcess leader(ld.path(), find_free_port());
        check(leader.start(), "R10: leader starts");
        RespClient l(leader.port());
        Reply role0 = l.cmd({"ROLE"});
        check(role0.type == Reply::Type::Array && role0.elems.size() == 3 && role0.elems[0].is_bulk("master") &&
                  role0.elems[2].type == Reply::Type::Array && role0.elems[2].elems.empty(),
              "R10: ROLE on a lone server: master, offset, no replicas (" + role0.describe() + ")");
        check(info_field(l, "replication", "role") == "master", "R10: INFO role:master");
        check(info_field(l, "replication", "connected_slaves") == "0", "R10: connected_slaves:0");

        ServerProcess follower(fd.path(), find_free_port(), replicaof_args(leader.port()));
        check(follower.start() && link_up(follower.port()), "R10: follower linked");
        l.cmd({"SET", "a", "1"});
        check(wait_until([&]()
                         { return info_field(l, "replication", "connected_slaves") == "1"; },
                         kConvergeMs),
              "R10: connected_slaves:1");
        check(info_field(l, "replication", "slave0").find("state=online") != std::string::npos,
              "R10: slave0 line reports state=online");

        // Offsets meet once the follower has acked everything (acks are sent
        // once a second, so allow a few seconds).
        bool offsets_meet = wait_until([&]()
                                       {
            Reply r = l.cmd({"ROLE"});
            if (r.type != Reply::Type::Array || r.elems.size() != 3 || r.elems[2].elems.size() != 1)
                return false;
            long long master_off = r.elems[1].integer;
            std::vector<std::string> rep = r.elems[2].elems[0].strings();
            return rep.size() == 3 && rep[0] == "127.0.0.1" && master_off > 0 &&
                   rep[2] == std::to_string(master_off); },
                                       kConvergeMs);
        check(offsets_meet, "R10: leader ROLE lists the replica with an acked offset equal to its own");

        RespClient f(follower.port());
        Reply role = f.cmd({"ROLE"});
        check(role.type == Reply::Type::Array && role.elems.size() == 5 && role.elems[0].is_bulk("slave") &&
                  role.elems[1].is_bulk("127.0.0.1") && role.elems[2].is_int(leader.port()) &&
                  role.elems[3].is_bulk("connected"),
              "R10: follower ROLE: slave, host, port, connected, offset (" + role.describe() + ")");
        check(info_field(f, "replication", "role") == "slave", "R10: follower INFO role:slave");
        check(info_field(f, "replication", "master_port") == std::to_string(leader.port()),
              "R10: follower INFO master_port");
    }
} // namespace

int main()
{
    test_r1_basic();
    test_r2_initial_sync();
    test_r3_read_only();
    test_r4_ttl();
    test_r5_follower_crash();
    test_r6_leader_crash();
    test_r7_promotion();
    test_r8_not_propagated();
    test_r10_introspection();
    return test_summary();
}
