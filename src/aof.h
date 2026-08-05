#pragma once

#include <vector>
#include <string>

// ---------------------------------------------------------------------------
// AOF (Append-Only File) persistence -- Phase 5.
//
// Always-on, hardcoded filename ("respstore.aof" in the process's current
// working directory) -- no config flag to disable it, per project decision.
// Fsync policy is "always": every logged write is fsync'd to disk before
// aof_log() returns (matches real Redis's appendfsync=always). Safest,
// slowest option -- no acknowledged write can be lost, but every write
// command pays a full fsync() round-trip.
//
// Log format: each write command is stored as its own RESP-encoded array
// (via encode_resp_array from resp_parser.h), i.e. the exact wire bytes a
// client would have sent -- reusing existing serialization rather than
// inventing a second format, per the plan's own note in resp_parser.h.
//
// Relative-time commands (SET ... EX/PX, EXPIRE) are never logged verbatim:
// cmd_set/cmd_expire in command_dispatch.cpp rewrite them into an absolute
// wall-clock PEXPIREAT entry before calling aof_log(), so replay restores
// the real remaining TTL rather than resetting it to the original full
// duration. See those handlers' comments for why a post-hoc query approach
// (checking the store's ttl() after the handler runs) would be wrong --
// a handler can return without mutating anything (e.g. SET...NX failing
// its check), and querying ttl() afterward in that case would read an
// unrelated pre-existing key's TTL, not "nothing happened."
// ---------------------------------------------------------------------------

// Opens (creating if necessary) the AOF file for appending. Call once at
// startup, before any writes occur and before aof_replay(). Fatal
// (fprintf + exit) if the file can't be opened -- a server that's supposed
// to persist writes shouldn't silently run as if it could.
void aof_init();

// Appends one write command to the AOF file in RESP wire format, then
// fsyncs. Silent no-op if aof_init() was never called for this process
// (treated as "AOF disabled", not an error -- see aof.cpp; this is what
// lets every existing unit test call execute_command()/SET/EXPIRE without
// touching the filesystem, since only main.cpp calls aof_init()). Also a
// silent no-op while a replay is in progress (see aof_replay()), to avoid
// writing back into the same file currently being read.
void aof_log(const std::vector<std::string> &args);

// Replays the AOF file from the beginning: parses each stored command and
// invokes execute_command() for each one, reusing all existing dispatch
// logic (including cross-store EXISTS/DEL/EXPIRE/TTL routing) rather than
// duplicating it. Call once at startup, after aof_init() and before the
// server starts accepting client connections. No-op if the file doesn't
// exist yet (fresh server) or is empty. Fatal if the file is corrupted
// (a protocol error mid-parse, or a truncated trailing command) --
// deliberately not silently skipped, since that could hide real
// corruption.
void aof_replay();

// Truncates the AOF file to zero length, in place, via the same fd
// aof_log() writes through (no separate open()). Called after a
// successful rdb_save() -- SAVE and BGSAVE's child both call this right
// after rdb_save() returns, since the fresh snapshot now supersedes every
// write the AOF had recorded; replaying a stale AOF on top of that
// snapshot at next startup would be redundant at best. Silent no-op if
// aof_init() was never called, mirroring aof_log()'s existing
// "not initialized = disabled" convention -- so this stays safe to call
// from anywhere rdb_save() is called, including future test code that
// doesn't call aof_init().
void aof_truncate();