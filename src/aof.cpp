#include "aof.h"
#include "command_dispatch.h"
#include "resp_parser.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace
{
    const char *const kAofPath = "respstore.aof";
    int g_aof_fd = -1;
    bool g_replaying = false;
}

void aof_init()
{
    g_aof_fd = open(kAofPath, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (g_aof_fd < 0)
    {
        std::fprintf(stderr, "FATAL: could not open AOF file '%s' for writing\n", kAofPath);
        std::exit(1);
    }
}

void aof_log(const std::vector<std::string> &args)
{
    if (g_replaying)
    {
        // Currently replaying this same file back through execute_command
        // at startup -- must not write back into it mid-read.
        return;
    }
    if (g_aof_fd < 0)
    {
        // aof_init() was never called in this process. Deliberately a
        // silent no-op, not a fatal error: every existing unit test binary
        // (test_datastore, test_hash_store, test_server, and friends)
        // calls execute_command() -- and therefore SET/EXPIRE, and
        // therefore this function -- directly, without ever calling
        // aof_init(), since they predate AOF and were never meant to touch
        // the filesystem. Only main.cpp (the real server) calls aof_init()
        // at startup. Treating "not initialized" as "AOF disabled" keeps
        // every existing test passing unmodified and avoids test runs
        // silently creating/writing a respstore.aof file as a side effect.
        return;
    }

    std::string entry = encode_resp_array(args);
    ssize_t written = write(g_aof_fd, entry.data(), entry.size());
    if (written < 0 || static_cast<size_t>(written) != entry.size())
    {
        std::fprintf(stderr, "FATAL: short write or error writing to AOF file\n");
        std::exit(1);
    }
    if (fsync(g_aof_fd) != 0)
    {
        std::fprintf(stderr, "FATAL: fsync failed on AOF file\n");
        std::exit(1);
    }
}

void aof_replay()
{
    FILE *f = std::fopen(kAofPath, "rb");
    if (f == nullptr)
    {
        // No AOF file yet -- fresh server, nothing to replay.
        return;
    }

    g_replaying = true;

    // Throwaway connection: replies get written into write_buffer by
    // execute_command() same as for a real client, but there is no socket
    // to flush them to during replay, so they're just discarded after
    // each command.
    ClientConnection replay_conn;

    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    {
        replay_conn.read_buffer.append(buf, n);

        while (true)
        {
            ParseOutcome outcome = try_parse_one_command(replay_conn);
            if (outcome.result == ParseResult::Incomplete)
            {
                break; // need more bytes from the file
            }
            if (outcome.result == ParseResult::ProtocolError)
            {
                std::fprintf(stderr,
                             "FATAL: AOF file is corrupted (protocol error during replay): %s\n",
                             outcome.error_message.c_str());
                std::exit(1);
            }
            execute_command(replay_conn, outcome.command);
            replay_conn.write_buffer.clear();
        }
    }

    if (!replay_conn.read_buffer.empty())
    {
        std::fprintf(stderr, "FATAL: AOF file ends with an incomplete command (truncated)\n");
        std::exit(1);
    }

    std::fclose(f);
    g_replaying = false;
}

void aof_truncate()
{
    if (g_aof_fd < 0)
    {
        // Mirrors aof_log()'s treatment of "not initialized" -- see that
        // function's comment for the full rationale (unit tests never
        // call aof_init(), so this must stay a no-op for them too).
        return;
    }
    if (ftruncate(g_aof_fd, 0) != 0)
    {
        std::fprintf(stderr, "FATAL: ftruncate failed on AOF file\n");
        std::exit(1);
    }
}