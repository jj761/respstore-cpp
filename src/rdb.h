#pragma once

// ---------------------------------------------------------------------------
// RDB (point-in-time snapshot) persistence -- Phase 5, second half.
//
// Always-on, hardcoded filename ("respstore.rdb" in the process's current
// working directory), matching AOF's convention of no config flag. Binary
// format, little-endian raw integers throughout, no compression (simplicity
// prioritized over compactness, consistent with this project's stated
// priority order):
//
//   [8 bytes magic "RESPRDB1"]
//   repeat until EOF:
//     [1 byte type tag: 0=string 1=hash 2=list 3=zset]
//     [4 bytes key length][key bytes]
//     [8 bytes expires_at: 0 = no TTL, else absolute wall-clock ms -- same
//       convention as AOF's PEXPIREAT]
//     [type-specific payload]
//
// Type-specific payloads:
//   string: [4B value len][value bytes]
//   hash:   [4B field count], then per field: [4B field len][field bytes]
//           [4B value len][value bytes]
//   list:   [4B item count], then per item: [4B len][bytes], written in
//           items deque order (front to back)
//   zset:   [4B member count], then per member: [4B member len]
//           [member bytes][8B score as double]
// ---------------------------------------------------------------------------

// Writes a full snapshot of all four stores to respstore.rdb.tmp, then
// atomically renames it to respstore.rdb, then truncates respstore.aof
// (the snapshot now supersedes everything the AOF had recorded). Used
// directly by cmd_save, and by the BGSAVE child (via the same function --
// no separate "child" code path; the child just calls this in its own
// process after fork()).
void rdb_save();

// Reads respstore.rdb if present and calls load_raw() on the appropriate
// store for each entry found, using the global store instances declared in
// command_dispatch.h. No-op if the file doesn't exist (fresh server).
// Fatal (fprintf + exit) on any format inconsistency (bad magic, truncated
// read) -- deliberately not silently skipped, mirroring aof_replay()'s
// treatment of corruption.
void rdb_load();