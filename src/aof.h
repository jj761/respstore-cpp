#pragma once

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// AOF (Append-Only File) persistence, segmented.
//
// The log is a series of segment files in the data directory:
//
//   respstore.aof.000001, respstore.aof.000002, ...
//
// Writes are appended to exactly one open segment, the one with the highest
// sequence number. aof_rotate() closes it and opens the next one; the
// sequence number of the segment just closed is what a snapshot "covers"
// (see rdb.h): every write in segments <= covered is inside that snapshot,
// every write in segments > covered is not. That single number is what
// makes recovery exactly-once without ever truncating a live file (the
// cause of the old BGSAVE data-loss bug, F1).
//
// Log format: each write command is stored as its own RESP-encoded array,
// i.e. the exact wire bytes a client would have sent, so replay reuses the
// normal parser and execute_command() instead of a second code path.
//
// fsync policy (see aof_set_fsync_policy): "always" (default) fsyncs before
// any reply to a write is sent, so no acknowledged write can be lost. All the
// writes executed in one pass of the event loop share that fsync (group
// commit: see aof_sync_owed). "everysec" fsyncs from the timer once per
// second; "no" leaves it to the OS.
// ---------------------------------------------------------------------------

enum class AofFsyncPolicy
{
    Always,
    EverySec,
    No
};

void aof_set_fsync_policy(AofFsyncPolicy policy);
AofFsyncPolicy aof_fsync_policy();

// If true (default), a torn final record in the LAST segment (an incomplete
// command left by a crash or power loss mid-write) is truncated away with a
// loud warning at startup. If false, it is fatal. A torn record in any other
// segment, or a protocol error anywhere, is always fatal.
void aof_set_load_truncated(bool allow);

// File name of segment `seq` (relative to the data directory).
std::string aof_segment_name(uint64_t seq);

// Sorted ascending list of the segment sequence numbers present on disk.
std::vector<uint64_t> aof_list_segments();

// Startup recovery. Deletes segments with seq <= covered_seq (already in the
// snapshot that was just loaded), replays the remaining ones in order with
// logging suppressed, then opens segment max(existing, covered_seq) + 1 for
// new writes. Returns false with a message in err on any fatal problem.
bool aof_startup(uint64_t covered_seq, std::string &err);

// Appends one write command (RESP-encoded) to the open segment's buffer;
// aof_write_pending() passes it to write(). A silent no-op if no segment is
// open (unit tests never call aof_startup(), so execute_command() works
// there without touching the filesystem), and while replaying.
void aof_log(const std::vector<std::string> &args);

// Passes every buffered record to write(), in one call when the kernel takes
// it all. The server calls it before sending any reply and at the end of
// every event-loop pass, so no reply leaves before its write has reached the
// kernel, and a pipeline of writes costs one write() instead of one per
// record (F22). Fatal (exit) if the write fails: the server must not
// acknowledge a write it could not make.
void aof_write_pending();

// True while aof_startup() is replaying segments.
bool aof_is_replaying();

// Under "always": true if records were written since the last fsync. While
// it is true, no reply may be sent to a client.
bool aof_sync_pending();

// Under "always": performs the owed fsync, if any (fatal on failure). The
// server calls it once per pass of the event loop, before sending replies.
void aof_sync_owed();

// fsyncs the open segment and closes it, opens the next one, fsyncs the
// directory, and returns the sequence number of the segment just closed.
// Returns 0 if the AOF is not open (unit tests).
uint64_t aof_rotate();

// Deletes every segment with seq <= covered_seq (never the open one) and
// fsyncs the directory. Returns how many files were removed.
int aof_delete_segments_upto(uint64_t covered_seq);

// Sequence number of the currently open segment (0 if none).
uint64_t aof_current_seq();

// Bytes written to the open segment since it was opened.
uint64_t aof_current_size();

// Called from the timer tick: under "everysec", fsyncs the open segment if
// anything was written since the last fsync.
void aof_periodic_fsync();

// Number of fsyncs of AOF segments since startup (INFO persistence).
uint64_t aof_fsync_count();

// Called on shutdown: fsyncs and closes the open segment.
void aof_close();

// fsync() on a directory, so a rename/create/unlink inside it is durable.
bool fsync_directory(const char *path);
