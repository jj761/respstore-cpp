#include "persistence.h"
#include "aof.h"
#include "rdb.h"
#include "server.h"

#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
    pid_t g_child_pid = -1;
    uint64_t g_child_covered = 0;
    long long g_last_save_time = 0;
    bool g_last_bgsave_ok = true;
    long long g_changes_since_save = 0;
    long long g_changes_at_child_start = 0;
    uint64_t g_snapshot_covered = 0;

    const char *crash_point()
    {
        static const char *point = std::getenv("RESPSTORE_CRASH_AT");
        return point;
    }

    // Removes temp files left by a save that was interrupted by a crash.
    void remove_stale_temp_files()
    {
        DIR *d = opendir(".");
        if (d == nullptr)
            return;
        std::string prefix = std::string(kRdbPath) + ".tmp";
        while (dirent *e = readdir(d))
        {
            if (std::strncmp(e->d_name, prefix.c_str(), prefix.size()) == 0)
                std::remove(e->d_name);
        }
        closedir(d);
    }

    void record_success(uint64_t covered)
    {
        g_last_save_time = static_cast<long long>(std::time(nullptr));
        g_snapshot_covered = covered;
    }
} // namespace

void crash_hook(const char *point)
{
    const char *want = crash_point();
    if (want != nullptr && std::strcmp(want, point) == 0)
    {
        std::fprintf(stderr, "CRASH HOOK: exiting at %s\n", point);
        _exit(std::strcmp(point, "child_fail") == 0 ? 1 : 99);
    }
}

bool persistence_startup(std::string &err)
{
    remove_stale_temp_files();

    RdbLoadResult snap = rdb_load();
    if (!snap.ok)
    {
        err = std::string("cannot load '") + kRdbPath + "': " + snap.error;
        return false;
    }
    if (snap.present)
    {
        std::printf("loaded snapshot v%d: %" PRIu64 " keys, covers AOF segments <= %" PRIu64 "\n",
                    snap.version, snap.keys, snap.covered_seq);
        g_snapshot_covered = snap.covered_seq;
    }

    if (!aof_startup(snap.covered_seq, err))
        return false;
    g_last_save_time = static_cast<long long>(std::time(nullptr));
    return true;
}

bool persistence_bgsave_in_progress()
{
    return g_child_pid > 0;
}

bool persistence_save(std::string &err)
{
    if (persistence_bgsave_in_progress())
    {
        err = "ERR Background save already in progress";
        return false;
    }
    uint64_t covered = aof_rotate();
    if (!rdb_save(covered, err))
    {
        err = "ERR " + err;
        return false;
    }
    crash_hook("after_rdb_rename");
    crash_hook("before_segment_delete");
    aof_delete_segments_upto(covered);
    record_success(covered);
    g_changes_since_save = 0;
    return true;
}

bool persistence_bgsave_start(std::string &err)
{
    if (persistence_bgsave_in_progress())
    {
        err = "ERR Background save already in progress";
        return false;
    }

    // Rotate in the parent, before fork: from this instant every new write
    // lands in segment covered+1, which the snapshot does not claim to
    // contain, so nothing written while the child runs can be lost.
    uint64_t covered = aof_rotate();

    pid_t pid = fork();
    if (pid < 0)
    {
        err = std::string("ERR fork failed: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0)
    {
        // Child: a frozen copy-on-write image of the dataset at fork time.
        // It only writes the snapshot file; it never touches the AOF or the
        // network, and _exit() skips the parent's destructors and atexit
        // handlers, which must not run twice.
        if (g_server != nullptr)
            g_server->close_fds_for_fork_child();
        crash_hook("child_fail");
        std::string child_err;
        bool ok = rdb_save(covered, child_err);
        if (!ok)
            std::fprintf(stderr, "BGSAVE child failed: %s\n", child_err.c_str());
        else
            crash_hook("after_rdb_rename");
        _exit(ok ? 0 : 1);
    }

    g_child_pid = pid;
    g_child_covered = covered;
    g_changes_at_child_start = g_changes_since_save;
    return true;
}

void persistence_poll_child()
{
    if (g_child_pid <= 0)
        return;
    int status = 0;
    pid_t r = waitpid(g_child_pid, &status, WNOHANG);
    if (r == 0)
        return; // still running
    pid_t finished = g_child_pid;
    g_child_pid = -1;

    bool ok = r == finished && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    g_last_bgsave_ok = ok;
    if (ok)
    {
        crash_hook("before_segment_delete");
        aof_delete_segments_upto(g_child_covered);
        record_success(g_child_covered);
        g_changes_since_save -= g_changes_at_child_start;
        std::printf("background save finished (covers AOF segments <= %" PRIu64 ")\n", g_child_covered);
    }
    else
    {
        // Keep every segment: the old snapshot plus the full log still
        // reproduce the dataset. Clean up the child's partial temp file.
        std::remove((std::string(kRdbPath) + ".tmp." + std::to_string(finished)).c_str());
        std::fprintf(stderr, "background save FAILED (status %d); AOF segments kept\n", status);
    }
}

void persistence_abort_bgsave()
{
    if (g_child_pid > 0)
    {
        kill(g_child_pid, SIGKILL);
        waitpid(g_child_pid, nullptr, 0);
        std::remove((std::string(kRdbPath) + ".tmp." + std::to_string(g_child_pid)).c_str());
        g_child_pid = -1;
    }
}

void persistence_shutdown()
{
    persistence_abort_bgsave();
    aof_close();
}

void persistence_note_write()
{
    ++g_changes_since_save;
}

PersistenceInfo persistence_info()
{
    PersistenceInfo info;
    info.bgsave_in_progress = persistence_bgsave_in_progress();
    info.last_save_time = g_last_save_time;
    info.last_bgsave_ok = g_last_bgsave_ok;
    info.changes_since_last_save = g_changes_since_save;
    info.aof_current_seq = aof_current_seq();
    info.aof_current_size = aof_current_size();
    info.snapshot_covered_seq = g_snapshot_covered;
    return info;
}
