// Checks on exactly what reaches the AOF (F9, F11): the log should hold
// one canonical record per real mutation and nothing for failed or no-op
// commands. Reads the newest AOF segment the real server wrote.

#include "test_util.h"

#include <algorithm>
#include <cstdlib>
#include <dirent.h>

using namespace test_util;

namespace
{
    // Splits a RESP log into its commands.
    std::vector<std::vector<std::string>> parse_log(const std::string &data)
    {
        std::vector<std::vector<std::string>> out;
        size_t pos = 0;
        auto line = [&](std::string &l)
        {
            size_t e = data.find("\r\n", pos);
            if (e == std::string::npos)
                return false;
            l = data.substr(pos, e - pos);
            pos = e + 2;
            return true;
        };
        std::string l;
        while (pos < data.size() && line(l) && !l.empty() && l[0] == '*')
        {
            int n = std::stoi(l.substr(1));
            std::vector<std::string> cmd;
            for (int i = 0; i < n && line(l); ++i)
            {
                size_t len = std::stoul(l.substr(1));
                cmd.push_back(data.substr(pos, len));
                pos += len + 2;
            }
            out.push_back(cmd);
        }
        return out;
    }

    std::string newest_aof(const std::string &dir)
    {
        std::vector<std::string> names;
        DIR *d = opendir(dir.c_str());
        while (dirent *e = readdir(d))
        {
            std::string n = e->d_name;
            if (n.rfind("respstore.aof", 0) == 0)
                names.push_back(n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        return names.empty() ? "" : dir + "/" + names.back();
    }
    long long info_field(RespClient &c, const std::string &section, const std::string &field)
    {
        Reply r = c.cmd({"INFO", section});
        size_t at = r.str.find(field + ":");
        if (at == std::string::npos)
            return -1;
        return std::atoll(r.str.c_str() + at + field.size() + 1);
    }

    // appendfsync always must not reply before the write is on disk, but it
    // does not need one fsync per write: every write executed in one pass of
    // the event loop can share a single fsync, as long as no reply leaves
    // before it (group commit, as Redis does).
    void test_group_commit()
    {
        TempDir dir;
        int port = find_free_port();
        ServerProcess s(dir.path(), port, {"--appendfsync", "always"});
        if (!s.start())
        {
            check(false, "group commit: server starts");
            return;
        }
        RespClient c(port);
        long long before = info_field(c, "persistence", "aof_fsyncs");
        check(before >= 0, "INFO persistence reports aof_fsyncs");

        constexpr int kPipeline = 16;
        std::string batch;
        for (int i = 0; i < kPipeline; ++i)
            batch += encode_command({"SET", "gc" + std::to_string(i), "v"});
        c.send_raw(batch);
        int ok = 0;
        for (int i = 0; i < kPipeline; ++i)
            ok += c.read_reply().is_ok() ? 1 : 0;
        long long after = info_field(c, "persistence", "aof_fsyncs");
        long long used = after - before;
        check(ok == kPipeline, "group commit: all 16 pipelined SETs acknowledged");
        check(used >= 1 && used <= 4,
              "group commit: 16 pipelined writes cost a few fsyncs, not one each (used " + std::to_string(used) + ")");

        s.kill9();
        ServerProcess s2(dir.path(), port);
        s2.start();
        RespClient c2(port);
        check(c2.cmd({"DBSIZE"}).is_int(kPipeline), "group commit: every acknowledged write survives kill -9");
    }

    // Write-class system calls (write, writev, ...) the process has made, from
    // /proc/<pid>/io. Replies go out with send(), which is not counted, so
    // under appendfsync no this counts only the writes to the AOF.
    long long write_syscalls(pid_t pid)
    {
        std::string io = read_file("/proc/" + std::to_string(pid) + "/io");
        size_t at = io.find("syscw:");
        if (at == std::string::npos)
            return -1;
        return std::atoll(io.c_str() + at + 6);
    }

    // The records of one client's pipelined writes are buffered and passed to
    // write() together, before the first of their replies is sent, instead of
    // one write() per record (F22). Redis does the same with its AOF buffer.
    void test_aof_write_batching()
    {
        TempDir dir;
        int port = find_free_port();
        ServerProcess s(dir.path(), port, {"--appendfsync", "no"});
        if (!s.start())
        {
            check(false, "AOF batching: server starts");
            return;
        }
        RespClient c(port);
        long long before = write_syscalls(s.pid());
        check(before >= 0, "AOF batching: /proc/<pid>/io reports syscw");

        constexpr int kPipeline = 16;
        std::string batch;
        for (int i = 0; i < kPipeline; ++i)
            batch += encode_command({"SET", "wb" + std::to_string(i), "v"});
        c.send_raw(batch);
        int ok = 0;
        for (int i = 0; i < kPipeline; ++i)
            ok += c.read_reply().is_ok() ? 1 : 0;
        long long used = write_syscalls(s.pid()) - before;
        check(ok == kPipeline, "AOF batching: all 16 pipelined SETs acknowledged");
        check(used >= 1 && used <= 4,
              "AOF batching: 16 pipelined writes cost a few write() calls, not one each (used " +
                  std::to_string(used) + ")");

        // Every acknowledged record is already in the file (written before
        // its reply was sent), so a process crash right now loses nothing.
        auto log = parse_log(read_file(newest_aof(dir.path())));
        int sets = 0;
        for (const auto &cmd : log)
            sets += (!cmd.empty() && cmd[0] == "SET") ? 1 : 0;
        check(sets == kPipeline, "AOF batching: all 16 records are in the AOF once their replies arrive");
        s.kill9();
        ServerProcess s2(dir.path(), port);
        s2.start();
        RespClient c2(port);
        check(c2.cmd({"DBSIZE"}).is_int(kPipeline), "AOF batching: every acknowledged write survives kill -9");
    }
} // namespace

int main()
{
    TempDir dir;
    int port = find_free_port();
    ServerProcess s(dir.path(), port);
    if (!s.start())
    {
        check(false, "server starts");
        return test_summary();
    }
    RespClient c(port);

    // F9: SET with a relative expiry is ONE canonical record with an
    // absolute deadline (no second PEXPIREAT record, no crash window).
    c.cmd({"SET", "ttlkey", "v", "EX", "100"});
    // F11: none of these change anything, so none may be logged.
    c.cmd({"SET", "ttlkey", "other", "NX"});     // NX on an existing key: no-op
    c.cmd({"DEL", "never_existed"});             // deletes nothing
    c.cmd({"SET", "notnum", "abc"});              // a real write (logged)
    c.cmd({"INCR", "notnum"});                    // error: not an integer
    c.cmd({"LPUSH", "onlykey"});                  // error: wrong arity
    c.cmd({"EXPIRE", "never_existed", "10"});    // no such key
    c.cmd({"HDEL", "never_existed", "f"});       // nothing removed
    c.cmd({"ZREM", "never_existed", "m"});       // nothing removed
    c.cmd({"LPOP", "never_existed"});            // nothing popped
    c.cmd({"PERSIST", "notnum"});                 // no TTL to remove
    // A relative EXPIRE becomes an absolute PEXPIREAT.
    c.cmd({"EXPIRE", "notnum", "50"});

    auto log = parse_log(read_file(newest_aof(dir.path())));
    std::string dump;
    for (const auto &cmd : log)
    {
        for (const auto &a : cmd)
            dump += a + " ";
        dump += "| ";
    }
    std::printf("AOF records: %s\n", dump.c_str());

    check(log.size() == 3, "F9/F11 exactly three records were logged (got " + std::to_string(log.size()) + ")");
    check(log.size() >= 1 && log[0].size() == 5 && log[0][0] == "SET" && log[0][3] == "PXAT",
          "F9 SET ... EX is logged as one record: SET key value PXAT <abs-ms>");
    check(log.size() >= 2 && log[1] == std::vector<std::string>{"SET", "notnum", "abc"},
          "F11 the real SET is logged verbatim");
    check(log.size() >= 3 && log[2].size() == 3 && log[2][0] == "PEXPIREAT",
          "EXPIRE is logged as an absolute PEXPIREAT");

    // And the canonical form replays to the same deadline.
    s.kill9();
    ServerProcess s2(dir.path(), port);
    s2.start();
    RespClient c2(port);
    Reply ttl = c2.cmd({"TTL", "ttlkey"});
    check(ttl.type == Reply::Type::Integer && ttl.integer >= 98 && ttl.integer <= 100,
          "F9 TTL survives replay of the canonical record (" + ttl.describe() + ")");

    test_group_commit();
    test_aof_write_batching();
    return test_summary();
}
