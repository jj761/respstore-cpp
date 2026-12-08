// Randomized crash-recovery test (WP2 acceptance).
//
// Each iteration: start the server on the same data directory, send random
// writes one at a time (plus occasional SAVE/BGSAVE), while a second thread
// SIGKILLs the server at a random moment. Then restart and compare the
// recovered state with a client-side model of every ACKNOWLEDGED write.
//
// The one command in flight when the kill landed may or may not have been
// applied (the server may have logged it but not replied yet), so for that
// key both outcomes are accepted, and the model adopts whichever happened.
//
// Iterations: RESPSTORE_CRASH_ITERATIONS (default 25 for ctest; the
// acceptance run uses 200). Seed: RESPSTORE_CRASH_SEED (default: time).

#include "test_util.h"

#include <atomic>
#include <map>
#include <random>

using namespace test_util;

namespace
{
    constexpr int kCounters = 4;
    constexpr int kStrings = 4;
    constexpr int kLists = 3;

    struct Model
    {
        std::map<std::string, long long> counters;          // missing = never written
        std::map<std::string, std::string> strings;         // missing = absent
        std::map<std::string, std::vector<std::string>> lists;
    };

    struct InFlight
    {
        std::vector<std::string> cmd;
        bool active = false;
    };

    std::string key(const char *prefix, int i) { return std::string(prefix) + std::to_string(i); }

    // Compares the server with the model, accepting the in-flight command as
    // either applied or not. Adopts the observed outcome into the model.
    bool verify_and_adopt(RespClient &c, Model &m, const InFlight &inflight, std::string &why)
    {
        for (int i = 0; i < kCounters; ++i)
        {
            std::string k = key("c", i);
            Reply r = c.cmd({"GET", k});
            long long expect = m.counters.count(k) ? m.counters[k] : 0;
            bool present = m.counters.count(k) > 0;
            long long got = r.type == Reply::Type::Bulk ? std::stoll(r.str) : 0;
            bool got_present = r.type == Reply::Type::Bulk;
            bool exact = got_present == present && got == expect;
            bool inflight_hit = inflight.active && inflight.cmd[0] == "INCR" && inflight.cmd[1] == k &&
                                got_present && got == expect + 1;
            if (!exact && !inflight_hit)
            {
                why = k + ": expected " + std::to_string(expect) + " got " + r.describe();
                return false;
            }
            if (got_present)
                m.counters[k] = got;
        }
        for (int i = 0; i < kStrings; ++i)
        {
            std::string k = key("s", i);
            Reply r = c.cmd({"GET", k});
            bool present = m.strings.count(k) > 0;
            bool exact = present ? r.is_bulk(m.strings[k]) : r.is_nil();
            bool inflight_hit = false;
            if (inflight.active && inflight.cmd[1] == k)
            {
                if (inflight.cmd[0] == "SET")
                    inflight_hit = r.is_bulk(inflight.cmd[2]);
                else if (inflight.cmd[0] == "DEL")
                    inflight_hit = r.is_nil();
            }
            if (!exact && !inflight_hit)
            {
                why = k + ": expected " + (present ? m.strings[k] : "(nil)") + " got " + r.describe();
                return false;
            }
            if (r.type == Reply::Type::Bulk)
                m.strings[k] = r.str;
            else
                m.strings.erase(k);
        }
        for (int i = 0; i < kLists; ++i)
        {
            std::string k = key("l", i);
            Reply r = c.cmd({"LRANGE", k, "0", "-1"});
            std::vector<std::string> got = r.strings();
            std::vector<std::string> expect = m.lists[k];
            std::vector<std::string> with_inflight = expect;
            if (inflight.active && inflight.cmd[0] == "RPUSH" && inflight.cmd[1] == k)
                with_inflight.push_back(inflight.cmd[2]);
            if (got != expect && got != with_inflight)
            {
                why = k + ": expected " + std::to_string(expect.size()) + " items, got " + std::to_string(got.size());
                return false;
            }
            m.lists[k] = got;
        }
        return true;
    }
} // namespace

int main()
{
    std::signal(SIGPIPE, SIG_IGN);
    int iterations = 25;
    if (const char *s = std::getenv("RESPSTORE_CRASH_ITERATIONS"))
        iterations = std::atoi(s);
    unsigned seed = static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count());
    if (const char *s = std::getenv("RESPSTORE_CRASH_SEED"))
        seed = static_cast<unsigned>(std::strtoul(s, nullptr, 10));
    std::printf("crash recovery: %d iterations, seed %u\n", iterations, seed);
    std::mt19937 rng(seed);

    TempDir dir;
    int port = find_free_port();
    Model model;
    int ok_iterations = 0;
    long long total_acked = 0;
    InFlight inflight;

    for (int it = 0; it < iterations; ++it)
    {
        ServerProcess server(dir.path(), port);
        if (!server.start(30000))
        {
            std::printf("iteration %d: server failed to start; log:\n%s\n", it, server.log().c_str());
            break;
        }
        RespClient c(port, 10000);

        // Check recovery from the previous iteration's crash first.
        std::string why;
        if (!verify_and_adopt(c, model, inflight, why))
        {
            std::printf("iteration %d: MISMATCH after restart: %s (seed %u)\n", it, why.c_str(), seed);
            break;
        }
        ++ok_iterations;
        inflight.active = false;

        // Kill at a random moment, 5..150 ms from now.
        pid_t pid = server.pid();
        int delay_ms = std::uniform_int_distribution<int>(5, 150)(rng);
        std::thread killer([pid, delay_ms]()
                           {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            ::kill(pid, SIGKILL); });

        std::uniform_int_distribution<int> pick(0, 99);
        std::uniform_int_distribution<int> idx(0, 1000);
        int counter = 0;
        while (true)
        {
            int p = pick(rng);
            std::vector<std::string> cmd;
            if (p < 30)
                cmd = {"INCR", key("c", idx(rng) % kCounters)};
            else if (p < 55)
                cmd = {"SET", key("s", idx(rng) % kStrings), "v" + std::to_string(it) + "_" + std::to_string(counter)};
            else if (p < 80)
                cmd = {"RPUSH", key("l", idx(rng) % kLists), "x" + std::to_string(it) + "_" + std::to_string(counter)};
            else if (p < 90)
                cmd = {"DEL", key("s", idx(rng) % kStrings)};
            else if (p < 97)
                cmd = {"BGSAVE"};
            else
                cmd = {"SAVE"};
            ++counter;

            bool is_write = cmd[0] != "BGSAVE" && cmd[0] != "SAVE";
            if (is_write)
            {
                inflight.cmd = cmd;
                inflight.active = true;
            }
            Reply r = c.cmd(cmd);
            if (r.type == Reply::Type::Timeout)
                break; // server died; inflight stays active (outcome unknown)
            if (!is_write)
                continue;
            // Acknowledged: apply to the model.
            inflight.active = false;
            ++total_acked;
            if (cmd[0] == "INCR")
                model.counters[cmd[1]] = (model.counters.count(cmd[1]) ? model.counters[cmd[1]] : 0) + 1;
            else if (cmd[0] == "SET")
                model.strings[cmd[1]] = cmd[2];
            else if (cmd[0] == "RPUSH")
                model.lists[cmd[1]].push_back(cmd[2]);
            else if (cmd[0] == "DEL")
                model.strings.erase(cmd[1]);
        }
        killer.join();
        server.kill9(); // reap
    }

    // Final restart and check.
    {
        ServerProcess server(dir.path(), port);
        bool started = server.start(30000);
        RespClient c(port, 10000);
        std::string why;
        bool final_ok = started && verify_and_adopt(c, model, inflight, why);
        if (!final_ok)
            std::printf("final check: %s\n", why.c_str());
        check(ok_iterations == iterations && final_ok,
              "every acknowledged write survived " + std::to_string(iterations) + " random kill -9 crashes (" +
                  std::to_string(total_acked) + " acknowledged writes)");
    }
    return test_summary();
}
