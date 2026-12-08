#pragma once
#include <functional>
#include <string>
#include <vector>
#include "resp_parser.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"

// ---------------------------------------------------------------------------
// Command dispatch.
//
// Each handler writes its RESP reply into conn.write_buffer and reports, via
// CommandContext, whether it actually changed the dataset and in what
// canonical form. execute_command() then passes exactly those records to
// record_write(), the single funnel that feeds the AOF and replication.
// Failed commands (wrong arity, wrong type, not an integer...) and no-op
// writes (DEL of a missing key, SET NX on an existing key) therefore never
// reach the log (F11).
//
// "Canonical" means replay-safe: relative times are turned into absolute
// wall-clock deadlines (SET ... EX 10 -> SET ... PXAT <ms>, EXPIRE ->
// PEXPIREAT), so replaying the log later, or on a replica, gives the same
// deadline rather than restarting the timer.
// ---------------------------------------------------------------------------
struct CommandContext
{
    bool mutated = false;
    std::vector<std::vector<std::string>> records; // empty + mutated => log the command as sent

    // The command changed state and replays correctly as sent.
    void dirty() { mutated = true; }

    // The command changed state; log `argv` (possibly several) instead.
    void log(std::vector<std::string> argv)
    {
        mutated = true;
        records.push_back(std::move(argv));
    }
};

using CommandHandler = void (*)(ClientConnection &, const std::vector<std::string> &, CommandContext &);

struct CommandSpec
{
    CommandHandler handler;
    bool is_write; // refused with -READONLY on a replica (see replication.h)
    // Reported by COMMAND, in Redis's convention: arity N > 0 means exactly
    // N words including the name, -N means at least N. first_key/last_key/
    // key_step locate the key arguments (last_key -1 = the last argument).
    int arity;
    int first_key;
    int last_key;
    int key_step;
};

// Commands executed since startup (INFO stats).
long long total_commands_processed();

// Looks up args[0] (case-insensitively) and invokes the matching handler,
// writing the RESP-encoded reply into conn.write_buffer. Unknown commands
// produce a "-ERR unknown command" reply.
void execute_command(ClientConnection &conn, const std::vector<std::string> &args);

// The one place a mutation is recorded: AOF append, change counter and
// replication stream. Not called during AOF replay.
void record_write(const std::vector<std::string> &argv);

// Removes `key` from all four stores. Used by the snapshot loader so a
// duplicate key in a snapshot (which a correct writer never produces) ends
// up in exactly one store, the last one read.
bool keyspace_delete(const std::string &key);

// TEST/INTROSPECTION hook: called with every record passed to
// record_write(). Pass nullptr to remove.
using WriteObserver = std::function<void(const std::vector<std::string> &)>;
void set_write_observer(WriteObserver observer);

// Names of every registered command, for the README and COMMAND.
std::vector<std::string> command_names();

// ---------------------------------------------------------------------------
// The four datastore instances. Raw globals on purpose, like g_server in
// server.h: the server is single-threaded and there is exactly one
// keyspace, so passing them through every handler signature would add noise
// without adding safety. rdb.cpp walks them via for_each()/load_raw().
// ---------------------------------------------------------------------------
extern StringStore g_string_store;
extern HashStore g_hash_store;
extern ListStore g_list_store;
extern ZsetStore g_zset_store;

// Current wall-clock time in milliseconds since the Unix epoch, the clock
// used for every absolute deadline on disk or on the wire.
long long wall_clock_now_ms();
