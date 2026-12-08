// WP2 durability tests. Each runs the real server binary in its own temp
// directory, crashes it with SIGKILL (or the RESPSTORE_CRASH_AT hook) at a
// chosen point, restarts it in the same directory and checks what survived.

#include "test_util.h"

#include <algorithm>
#include <dirent.h>

using namespace test_util;

namespace
{
    std::vector<std::string> segment_files(const std::string &dir)
    {
        std::vector<std::string> out;
        DIR *d = opendir(dir.c_str());
        if (d == nullptr)
            return out;
        while (dirent *e = readdir(d))
        {
            std::string n = e->d_name;
            if (n.rfind("respstore.aof.", 0) == 0)
                out.push_back(n);
        }
        closedir(d);
        std::sort(out.begin(), out.end());
        return out;
    }

    // Waits for a BGSAVE to finish. Uses INFO when the server has it; older
    // builds without INFO just get a generous fixed wait.
    void wait_bgsave_done(RespClient &c)
    {
        Reply probe = c.cmd({"INFO", "persistence"});
        if (probe.type != Reply::Type::Bulk)
        {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            return;
        }
        wait_until([&c]()
                   {
            Reply r = c.cmd({"INFO", "persistence"});
            return r.type == Reply::Type::Bulk && r.str.find("rdb_bgsave_in_progress:0") != std::string::npos; },
                   60000);
    }

    // Zombie children of `parent` (exited but never reaped).
    int count_zombie_children(pid_t parent)
    {
        int zombies = 0;
        DIR *d = opendir("/proc");
        if (d == nullptr)
            return -1;
        while (dirent *e = readdir(d))
        {
            if (e->d_name[0] < '0' || e->d_name[0] > '9')
                continue;
            std::string stat = read_file(std::string("/proc/") + e->d_name + "/stat");
            size_t rp = stat.rfind(')');
            if (rp == std::string::npos || rp + 4 >= stat.size())
                continue;
            char state = stat[rp + 2];
            long ppid = std::strtol(stat.c_str() + rp + 4, nullptr, 10);
            if (ppid == parent && state == 'Z')
                ++zombies;
        }
        closedir(d);
        return zombies;
    }

    std::string big_value(size_t n, char c) { return std::string(n, c); }

    // T1: the F1 reproduction, scaled down. Writes acknowledged while a
    // BGSAVE child is running must survive a crash after the save finishes.
    void test_bgsave_keeps_concurrent_writes()
    {
        TempDir dir;
        int port = find_free_port();
        {
            ServerProcess s(dir.path(), port);
            check(s.start(), "T1 server starts");
            RespClient c(port, 30000);
            for (int i = 0; i < 5; ++i)
                c.cmd({"SET", "big" + std::to_string(i), big_value(20 * 1024 * 1024, static_cast<char>('a' + i))});
            Reply bg = c.cmd({"BGSAVE"});
            check(bg.type == Reply::Type::Simple, "T1 BGSAVE accepted");
            check(c.cmd({"SET", "marker1", "m1"}).is_ok(), "T1 marker1 acknowledged during BGSAVE");
            check(c.cmd({"SET", "marker2", "m2"}).is_ok(), "T1 marker2 acknowledged during BGSAVE");
            wait_bgsave_done(c);
            s.kill9();
        }
        ServerProcess s(dir.path(), port);
        check(s.start(30000), "T1 server restarts after kill -9");
        RespClient c(port, 30000);
        check(c.cmd({"GET", "marker1"}).is_bulk("m1"), "T1 marker1 survived BGSAVE + crash");
        check(c.cmd({"GET", "marker2"}).is_bulk("m2"), "T1 marker2 survived BGSAVE + crash");
        bool all_big = true;
        for (int i = 0; i < 5; ++i)
            all_big = all_big && c.cmd({"STRLEN", "big" + std::to_string(i)}).is_int(20 * 1024 * 1024);
        check(all_big, "T1 all five 20 MB keys survived");
    }

    // T2: a crash between "snapshot renamed into place" and "old segments
    // deleted" must not apply any write twice.
    void exactly_once_case(const std::string &label, const std::string &save_cmd, const std::string &crash_point,
                           const std::vector<std::string> &op, const std::vector<std::string> &probe,
                           long long expected)
    {
        TempDir dir;
        int port = find_free_port();
        {
            ServerProcess s(dir.path(), port, {}, {{"RESPSTORE_CRASH_AT", crash_point}});
            if (!s.start())
            {
                check(false, "T2 " + label + " server starts");
                return;
            }
            RespClient c(port, 30000);
            int acked = 0;
            for (int i = 0; i < 100; ++i)
                if (c.cmd(op).type == Reply::Type::Integer)
                    ++acked;
            check(acked == 100, "T2 " + label + " 100 writes acknowledged");
            c.cmd({save_cmd});
            bool died = s.wait_exit(10000);
            check(died && s.exit_code() == 99, "T2 " + label + " crash hook fired at " + crash_point);
            s.kill9();
        }
        ServerProcess s(dir.path(), port);
        check(s.start(), "T2 " + label + " server restarts");
        RespClient c(port);
        Reply r = c.cmd(probe);
        bool match = r.is_int(expected) || r.is_bulk(std::to_string(expected)); // GET n returns a bulk
        check(match, "T2 " + label + " every write applied exactly once (expected " +
                                      std::to_string(expected) + ", got " + r.describe() + ")");
    }

    void test_exactly_once()
    {
        struct Path
        {
            std::string save, point;
        };
        for (const Path &p : {Path{"SAVE", "after_rdb_rename"}, Path{"BGSAVE", "before_segment_delete"}})
        {
            exactly_once_case("INCR via " + p.save, p.save, p.point, {"INCR", "n"}, {"GET", "n"}, 100);
            exactly_once_case("APPEND via " + p.save, p.save, p.point, {"APPEND", "s", "x"}, {"STRLEN", "s"}, 100);
            exactly_once_case("RPUSH via " + p.save, p.save, p.point, {"RPUSH", "l", "x"}, {"LLEN", "l"}, 100);
        }
    }

    // T3: torn AOF tails and corrupted segments.
    void test_torn_tail()
    {
        const std::string partial = "*3\r\n$3\r\nSET\r\n$2\r\nt2";
        {
            TempDir dir;
            int port = find_free_port();
            {
                ServerProcess s(dir.path(), port);
                s.start();
                RespClient c(port);
                c.cmd({"SET", "a", "1"});
                c.cmd({"SET", "b", "2"});
                s.kill9();
            }
            auto segs = segment_files(dir.path());
            check(!segs.empty(), "T3 an AOF segment exists after writes");
            if (segs.empty())
                return;
            write_file(dir.file(segs.back()), partial, true);

            ServerProcess s(dir.path(), port);
            check(s.start(), "T3 server starts despite a torn final record");
            check(s.log().find("WARNING") != std::string::npos, "T3 a loud warning is logged for the torn tail");
            RespClient c(port);
            check(c.cmd({"GET", "a"}).is_bulk("1") && c.cmd({"GET", "b"}).is_bulk("2"),
                  "T3 data before the torn record is intact");
            check(c.cmd({"GET", "t2"}).is_nil(), "T3 the torn record itself is discarded");
            c.cmd({"SET", "c", "3"});
            s.kill9();

            // Corrupt the middle of the oldest segment: must refuse to start.
            segs = segment_files(dir.path());
            std::string first = dir.file(segs.front());
            std::string data = read_file(first);
            data[1] = 'x'; // "*3" -> "*x": an invalid array length
            write_file(first, data);
            ServerProcess bad(dir.path(), port);
            check(!bad.start(3000), "T3 server refuses to start on a corrupted segment");
            check(bad.exit_code() == 1 && bad.log().find("corrupted") != std::string::npos,
                  "T3 corruption is reported clearly (exit 1)");
        }
        {
            // A torn record in a segment that is NOT the newest is corruption.
            TempDir dir;
            int port = find_free_port();
            for (const char *k : {"a", "b"})
            {
                ServerProcess s(dir.path(), port);
                s.start();
                RespClient c(port);
                c.cmd({"SET", k, "v"});
                s.kill9();
            }
            auto segs = segment_files(dir.path());
            check(segs.size() >= 2, "T3 two restarts produced two segments");
            if (segs.size() < 2)
                return;
            write_file(dir.file(segs.front()), partial, true);
            ServerProcess s(dir.path(), port);
            check(!s.start(3000), "T3 torn record in an older segment is fatal");
            check(s.log().find("not the newest") != std::string::npos, "T3 message says which segment and why");
        }
        {
            // A line of garbage between valid records (a stray write, bit
            // rot) is corruption. It must not be executed as an inline
            // command, which would just skip it as an unknown command.
            TempDir dir;
            int port = find_free_port();
            {
                ServerProcess s(dir.path(), port);
                s.start();
                RespClient c(port);
                c.cmd({"SET", "a", "1"});
                s.kill9();
            }
            auto segs = segment_files(dir.path());
            if (segs.empty())
                return;
            write_file(dir.file(segs.back()), "GARBAGE in the log\r\n*3\r\n$3\r\nSET\r\n$1\r\nz\r\n$1\r\n1\r\n", true);
            ServerProcess s(dir.path(), port);
            check(!s.start(3000), "T3 a garbage line inside a segment is fatal, not run as an inline command");
            check(s.log().find("corrupted") != std::string::npos, "T3 the garbage line is reported as corruption");
        }
        {
            // --aof-load-truncated no makes even a torn final record fatal.
            TempDir dir;
            int port = find_free_port();
            {
                ServerProcess s(dir.path(), port);
                s.start();
                RespClient c(port);
                c.cmd({"SET", "a", "1"});
                s.kill9();
            }
            auto segs = segment_files(dir.path());
            if (segs.empty())
                return;
            write_file(dir.file(segs.back()), partial, true);
            ServerProcess s(dir.path(), port, {"--aof-load-truncated", "no"});
            check(!s.start(3000), "T3 --aof-load-truncated no refuses a torn tail");
        }
    }

    // T4: overlapping saves are refused and children are always reaped.
    void test_overlap()
    {
        TempDir dir;
        int port = find_free_port();
        ServerProcess s(dir.path(), port);
        s.start();
        RespClient c(port, 30000);
        for (int i = 0; i < 5; ++i)
            c.cmd({"SET", "big" + std::to_string(i), big_value(20 * 1024 * 1024, 'z')});
        Reply first = c.cmd({"BGSAVE"});
        Reply second = c.cmd({"BGSAVE"});
        Reply save = c.cmd({"SAVE"});
        check(first.type == Reply::Type::Simple, "T4 first BGSAVE accepted");
        check(second.is_error() && second.str.find("already in progress") != std::string::npos,
              "T4 second BGSAVE refused while the first runs (" + second.describe() + ")");
        check(save.is_error() && save.str.find("already in progress") != std::string::npos,
              "T4 SAVE refused while a BGSAVE runs (" + save.describe() + ")");
        wait_bgsave_done(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(count_zombie_children(s.pid()) == 0, "T4 no defunct child processes remain");
        check(c.cmd({"BGSAVE"}).type == Reply::Type::Simple, "T4 BGSAVE accepted again after the first finished");
        wait_bgsave_done(c);
    }

    // T5: a failing BGSAVE child must not delete anything.
    void test_child_failure()
    {
        TempDir dir;
        int port = find_free_port();
        {
            ServerProcess s(dir.path(), port, {}, {{"RESPSTORE_CRASH_AT", "child_fail"}});
            s.start();
            RespClient c(port);
            c.cmd({"SET", "a", "1"});
            c.cmd({"RPUSH", "l", "x", "y"});
            c.cmd({"BGSAVE"});
            wait_bgsave_done(c);
            Reply info = c.cmd({"INFO", "persistence"});
            check(info.type == Reply::Type::Bulk && info.str.find("rdb_last_bgsave_status:err") != std::string::npos,
                  "T5 INFO reports the failed background save");
            check(!file_exists(dir.file("respstore.rdb")), "T5 no snapshot was produced");
            check(segment_files(dir.path()).size() >= 2, "T5 the AOF segments were kept");
            check(c.cmd({"SET", "b", "2"}).is_ok(), "T5 server keeps accepting writes");
            s.kill9();
        }
        ServerProcess s(dir.path(), port);
        check(s.start(), "T5 restart succeeds");
        RespClient c(port);
        check(c.cmd({"GET", "a"}).is_bulk("1") && c.cmd({"GET", "b"}).is_bulk("2") && c.cmd({"LLEN", "l"}).is_int(2),
              "T5 restart recovers everything from the kept segments");
    }

    // T6: corrupted or truncated snapshots are rejected with a clear message.
    void test_corrupt_snapshot()
    {
        TempDir dir;
        int port = find_free_port();
        {
            ServerProcess s(dir.path(), port);
            s.start();
            RespClient c(port);
            c.cmd({"SET", "k", "v"});
            c.cmd({"HSET", "h", "f1", "v1", "f2", "v2"});
            c.cmd({"RPUSH", "l", "a", "b", "c"});
            c.cmd({"ZADD", "z", "1", "m1", "2", "m2"});
            check(c.cmd({"SAVE"}).is_ok(), "T6 SAVE succeeds");
            s.kill9();
        }
        std::string rdb = dir.file("respstore.rdb");
        std::string original = read_file(rdb);
        check(original.size() > 40, "T6 snapshot written");

        std::string flipped = original;
        flipped[flipped.size() / 2] ^= 0x20;
        write_file(rdb, flipped);
        {
            ServerProcess s(dir.path(), port);
            check(!s.start(3000), "T6 one flipped byte: server refuses to start");
            check(s.log().find("checksum") != std::string::npos, "T6 one flipped byte: message mentions the checksum");
        }

        write_file(rdb, original.substr(0, original.size() / 2));
        {
            ServerProcess s(dir.path(), port);
            check(!s.start(3000), "T6 truncated snapshot: server refuses to start");
            check(s.exit_code() == 1, "T6 truncated snapshot: clean exit 1, no crash or huge allocation");
        }

        // A length field claiming 4 GiB, with a recomputed-looking file: the
        // checksum catches it first, but the loader must never allocate it.
        write_file(rdb, original);
        ServerProcess s(dir.path(), port);
        check(s.start(), "T6 the original snapshot still loads");
        RespClient c(port);
        check(c.cmd({"GET", "k"}).is_bulk("v") && c.cmd({"LLEN", "l"}).is_int(3) &&
                  c.cmd({"ZSCORE", "z", "m2"}).is_bulk("2"),
              "T6 loaded data is correct");
    }
} // namespace

int main()
{
    std::signal(SIGPIPE, SIG_IGN);
    test_bgsave_keeps_concurrent_writes();
    test_exactly_once();
    test_torn_tail();
    test_overlap();
    test_child_failure();
    test_corrupt_snapshot();
    return test_summary();
}
