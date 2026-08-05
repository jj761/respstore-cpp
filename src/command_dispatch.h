#pragma once
#include <string>
#include <vector>
#include <functional>
#include "resp_parser.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"

// ---------------------------------------------------------------------------
// Command dispatch table. is_write is recorded per-command now (Phase 2)
// even though nothing consumes it yet, so Phase 5 (AOF) and Phase 6
// (replication) don't have to retrofit a write/read classification later --
// per the original plan.
// ---------------------------------------------------------------------------
using CommandHandler = std::function<void(ClientConnection &, const std::vector<std::string> &)>;

struct CommandSpec
{
    CommandHandler handler;
    bool is_write;
    bool self_logs_aof = false;
};

// Looks up args[0] (case-insensitively) and invokes the matching handler,
// writing the RESP-encoded reply into conn.write_buffer. Unknown commands
// produce a "-ERR unknown command" reply.
//
// Deliberately NOT implemented yet: the follower read-only check
// (conn.is_master_link / server replication role) from the plan's
// execute_command design. That requires a Role/server_role concept that
// does not exist anywhere in the codebase as of Phase 2 -- adding it here
// would mean inventing state with no other consumer. Belongs to Phase 6.
void execute_command(ClientConnection &conn, const std::vector<std::string> &args);

// ---------------------------------------------------------------------------
// The four datastore instances, formerly anonymous-namespace statics local
// to command_dispatch.cpp. Given external linkage here (Phase 5, RDB work)
// so rdb.cpp can walk them via for_each()/load_raw() without duplicating
// dispatch logic -- same rationale, and same g_server-style raw-global
// pattern, as the Server* global declared in server.h.
// ---------------------------------------------------------------------------
extern StringStore g_string_store;
extern HashStore g_hash_store;
extern ListStore g_list_store;
extern ZsetStore g_zset_store;

// Current wall-clock time in milliseconds since the Unix epoch. Formerly
// anonymous-namespace-local; given external linkage so rdb.cpp can use the
// same conversion for RDB's TTL representation as AOF's PEXPIREAT already
// does (see command_dispatch.cpp's original comment on this function,
// carried forward unchanged).
long long wall_clock_now_ms();