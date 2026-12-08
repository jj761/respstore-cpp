#include "aof.h"
#include "command_dispatch.h"
#include "resp_parser.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
    const char *const kSegmentPrefix = "respstore.aof.";
    // The single-file AOF written by versions before segmentation. Migrated
    // to segment 1 on first startup (see migrate_legacy_aof).
    const char *const kLegacyAofPath = "respstore.aof";

    int g_aof_fd = -1;
    uint64_t g_current_seq = 0;
    uint64_t g_current_size = 0;
    bool g_replaying = false;
    bool g_dirty_since_fsync = false;
    bool g_load_truncated = true;
    AofFsyncPolicy g_policy = AofFsyncPolicy::Always;
    uint64_t g_fsync_count = 0; // fsyncs of AOF segments, for INFO
    bool g_sync_owed = false;   // "always": written records not yet fsynced
    // Records logged but not yet passed to write(). aof_write_pending()
    // empties it before any reply leaves and at the end of every event-loop
    // pass, so a pipeline of writes costs one write() instead of one each
    // (F22).
    std::string g_pending;

    bool parse_segment_name(const char *name, uint64_t &seq)
    {
        size_t plen = std::strlen(kSegmentPrefix);
        if (std::strncmp(name, kSegmentPrefix, plen) != 0)
            return false;
        const char *digits = name + plen;
        if (*digits == '\0')
            return false;
        uint64_t v = 0;
        for (const char *p = digits; *p; ++p)
        {
            if (*p < '0' || *p > '9')
                return false;
            v = v * 10 + static_cast<uint64_t>(*p - '0');
        }
        seq = v;
        return v > 0;
    }

    bool open_segment(uint64_t seq, std::string &err)
    {
        std::string name = aof_segment_name(seq);
        int fd = open(name.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0)
        {
            err = "could not open AOF segment '" + name + "': " + std::strerror(errno);
            return false;
        }
        struct stat st;
        g_current_size = (fstat(fd, &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
        g_aof_fd = fd;
        g_current_seq = seq;
        // The new file's directory entry must be durable too, otherwise a
        // power loss could lose the whole segment even though every write
        // inside it was fsynced.
        fsync_directory(".");
        return true;
    }

    // Upgrade path from the pre-segmentation layout: the old single
    // respstore.aof only ever held writes made after the last snapshot, which
    // is exactly what an uncovered segment 1 means.
    bool migrate_legacy_aof(std::string &err)
    {
        struct stat st;
        if (stat(kLegacyAofPath, &st) != 0)
            return true;
        if (!aof_list_segments().empty())
        {
            err = std::string("both legacy '") + kLegacyAofPath +
                  "' and segmented AOF files exist; refusing to guess which is current";
            return false;
        }
        std::string target = aof_segment_name(1);
        if (rename(kLegacyAofPath, target.c_str()) != 0)
        {
            err = std::string("could not migrate legacy AOF: ") + std::strerror(errno);
            return false;
        }
        fsync_directory(".");
        std::fprintf(stderr, "NOTICE: migrated legacy %s to %s\n", kLegacyAofPath, target.c_str());
        return true;
    }

    // Replays one segment. `is_last` enables torn-tail recovery.
    bool replay_segment(uint64_t seq, bool is_last, std::string &err)
    {
        std::string name = aof_segment_name(seq);
        FILE *f = std::fopen(name.c_str(), "rb");
        if (f == nullptr)
        {
            err = "could not open AOF segment '" + name + "' for replay: " + std::strerror(errno);
            return false;
        }

        // Throwaway connection: replies go into its write_buffer and are
        // discarded after each command.
        ClientConnection replay_conn;
        replay_conn.allow_inline = false; // a non-RESP line here is corruption
        uint64_t bytes_fed = 0;
        uint64_t commands = 0;
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
        {
            replay_conn.read_buffer.append(buf, n);
            bytes_fed += n;
            while (true)
            {
                ParseOutcome outcome = try_parse_one_command(replay_conn);
                if (outcome.result == ParseResult::Incomplete)
                    break;
                if (outcome.result == ParseResult::ProtocolError)
                {
                    std::fclose(f);
                    uint64_t at = bytes_fed - replay_conn.unparsed_input();
                    err = "AOF segment '" + name + "' is corrupted at byte " + std::to_string(at) +
                          " (" + outcome.error_message + ")";
                    return false;
                }
                execute_command(replay_conn, outcome.command);
                replay_conn.write_buffer.clear();
                ++commands;
            }
        }
        std::fclose(f);

        if (!replay_conn.read_buffer.empty())
        {
            uint64_t good = bytes_fed - replay_conn.read_buffer.size();
            if (!is_last)
            {
                err = "AOF segment '" + name + "' ends with an incomplete command at byte " +
                      std::to_string(good) + ", but it is not the newest segment (corruption, not a torn write)";
                return false;
            }
            if (!g_load_truncated)
            {
                err = "AOF segment '" + name + "' ends with an incomplete command at byte " +
                      std::to_string(good) + " (start with --aof-load-truncated yes to discard it)";
                return false;
            }
            if (truncate(name.c_str(), static_cast<off_t>(good)) != 0)
            {
                err = "could not truncate torn AOF tail in '" + name + "': " + std::strerror(errno);
                return false;
            }
            int fd = open(name.c_str(), O_WRONLY);
            if (fd >= 0)
            {
                fsync(fd);
                close(fd);
            }
            std::fprintf(stderr,
                         "WARNING: AOF segment '%s' ended with an incomplete command (a write torn by a "
                         "crash). Discarded the last %zu bytes; %" PRIu64 " complete commands were kept.\n",
                         name.c_str(), replay_conn.read_buffer.size(), commands);
        }
        return true;
    }
} // namespace

void aof_set_fsync_policy(AofFsyncPolicy policy) { g_policy = policy; }
AofFsyncPolicy aof_fsync_policy() { return g_policy; }
void aof_set_load_truncated(bool allow) { g_load_truncated = allow; }
bool aof_is_replaying() { return g_replaying; }
uint64_t aof_current_seq() { return g_current_seq; }
uint64_t aof_current_size() { return g_current_size; }

std::string aof_segment_name(uint64_t seq)
{
    char name[64];
    std::snprintf(name, sizeof(name), "%s%06" PRIu64, kSegmentPrefix, seq);
    return name;
}

std::vector<uint64_t> aof_list_segments()
{
    std::vector<uint64_t> out;
    DIR *d = opendir(".");
    if (d == nullptr)
        return out;
    while (dirent *e = readdir(d))
    {
        uint64_t seq = 0;
        if (parse_segment_name(e->d_name, seq))
            out.push_back(seq);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

bool aof_startup(uint64_t covered_seq, std::string &err)
{
    if (!migrate_legacy_aof(err))
        return false;

    std::vector<uint64_t> segments = aof_list_segments();
    uint64_t max_seq = covered_seq;
    std::vector<uint64_t> to_replay;
    int stale = 0;
    for (uint64_t seq : segments)
    {
        max_seq = std::max(max_seq, seq);
        if (seq <= covered_seq)
        {
            // Already inside the snapshot: a crash happened after the
            // snapshot was renamed into place but before these were deleted.
            std::remove(aof_segment_name(seq).c_str());
            ++stale;
        }
        else
        {
            to_replay.push_back(seq);
        }
    }
    if (stale > 0)
    {
        fsync_directory(".");
        std::fprintf(stderr, "NOTICE: removed %d AOF segment(s) already covered by the snapshot (seq <= %" PRIu64 ")\n",
                     stale, covered_seq);
    }

    g_replaying = true;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < to_replay.size(); ++i)
    {
        if (!replay_segment(to_replay[i], i + 1 == to_replay.size(), err))
        {
            g_replaying = false;
            return false;
        }
    }
    g_replaying = false;
    if (!to_replay.empty())
    {
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::printf("replayed %zu AOF segment(s) in %.1f ms\n", to_replay.size(), ms);
    }

    // Always start a fresh segment rather than appending to the last one:
    // the last one may just have had a torn tail cut off, and a fresh file
    // keeps "one segment per process lifetime between rotations" simple.
    return open_segment(max_seq + 1, err);
}

void aof_log(const std::vector<std::string> &args)
{
    if (g_replaying || g_aof_fd < 0)
    {
        // Replaying: must not write back into the log being read.
        // Not open: unit tests call execute_command() without any
        // persistence; treating that as "AOF disabled" keeps them from
        // touching the filesystem.
        return;
    }

    // Encoded straight into the buffer: no temporary string per record (F23).
    size_t before = g_pending.size();
    append_resp_array(g_pending, args);
    g_current_size += g_pending.size() - before;

    // The record reaches the file in aof_write_pending(), which the server
    // calls before it sends any reply. Under "always" the fsync is owed, not
    // done here either: the server calls
    // aof_sync_owed() once per pass of the event loop, before it sends any
    // reply, so every write of that pass shares one fsync (group commit).
    if (g_policy == AofFsyncPolicy::Always)
        g_sync_owed = true;
    else
        g_dirty_since_fsync = true;
}

void aof_write_pending()
{
    if (g_pending.empty() || g_aof_fd < 0)
        return;
    size_t off = 0;
    while (off < g_pending.size())
    {
        ssize_t written = write(g_aof_fd, g_pending.data() + off, g_pending.size() - off);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            std::fprintf(stderr, "FATAL: error writing to AOF: %s\n", std::strerror(errno));
            std::exit(1);
        }
        off += static_cast<size_t>(written);
    }
    g_pending.clear();
}

bool aof_sync_pending() { return g_sync_owed; }

void aof_sync_owed()
{
    if (!g_sync_owed || g_aof_fd < 0)
        return;
    aof_write_pending();
    if (fdatasync(g_aof_fd) != 0)
    {
        std::fprintf(stderr, "FATAL: fsync failed on AOF: %s\n", std::strerror(errno));
        std::exit(1);
    }
    ++g_fsync_count;
    g_sync_owed = false;
}

uint64_t aof_rotate()
{
    if (g_aof_fd < 0)
        return 0;
    uint64_t closed = g_current_seq;
    aof_write_pending(); // buffered records belong to the segment being closed
    if (fsync(g_aof_fd) != 0)
    {
        std::fprintf(stderr, "FATAL: fsync failed on AOF during rotation: %s\n", std::strerror(errno));
        std::exit(1);
    }
    close(g_aof_fd);
    g_aof_fd = -1;
    g_dirty_since_fsync = false;
    g_sync_owed = false; // the fsync above covered it
    std::string err;
    if (!open_segment(closed + 1, err))
    {
        std::fprintf(stderr, "FATAL: %s\n", err.c_str());
        std::exit(1);
    }
    return closed;
}

int aof_delete_segments_upto(uint64_t covered_seq)
{
    int removed = 0;
    for (uint64_t seq : aof_list_segments())
    {
        if (seq <= covered_seq && seq != g_current_seq)
        {
            if (std::remove(aof_segment_name(seq).c_str()) == 0)
                ++removed;
        }
    }
    if (removed > 0)
        fsync_directory(".");
    return removed;
}

void aof_periodic_fsync()
{
    if (g_aof_fd >= 0 && g_dirty_since_fsync && g_policy == AofFsyncPolicy::EverySec)
    {
        aof_write_pending();
        fdatasync(g_aof_fd);
        ++g_fsync_count;
        g_dirty_since_fsync = false;
    }
}

uint64_t aof_fsync_count() { return g_fsync_count; }

void aof_close()
{
    if (g_aof_fd >= 0)
    {
        aof_write_pending();
        fsync(g_aof_fd);
        close(g_aof_fd);
        g_aof_fd = -1;
    }
}

bool fsync_directory(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}
