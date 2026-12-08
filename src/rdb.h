#pragma once

#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// RDB (point-in-time snapshot) persistence, format version 2 (WP2).
//
// Binary, little-endian raw integers (x86-64 only, a documented assumption),
// no compression:
//
//   [8 bytes magic "RESPRDB2"]
//   [8 bytes covered_seq: every AOF segment with seq <= this is already
//    reflected in the snapshot; see aof.h]
//   repeat:
//     [1 byte type tag: 0=string 1=hash 2=list 3=zset]
//     [4 bytes key length][key bytes]
//     [8 bytes expires_at: 0 = no TTL, else absolute wall-clock ms]
//     [type-specific payload]
//   [1 byte 0xFF end marker]
//   [4 bytes CRC32 (IEEE) of every byte before it]
//
// Type-specific payloads:
//   string: [4B value len][value bytes]
//   hash:   [4B field count], then per field: [4B len][field][4B len][value]
//   list:   [4B item count], then per item: [4B len][bytes], front to back
//   zset:   [4B member count], then per member: [4B len][member][8B double]
//
// The loader verifies the CRC before touching any store, and checks every
// length field against the bytes actually remaining, so a corrupt or
// truncated file is rejected with a clear message instead of loading
// garbage or allocating a garbage-sized buffer. Version 1 files
// ("RESPRDB1", no covered_seq, no end marker, no CRC) are still readable,
// as a migration path; they load with covered_seq = 0.
// ---------------------------------------------------------------------------

struct RdbLoadResult
{
    bool ok = true;           // false: error holds the reason
    bool present = false;     // false: no snapshot file existed
    int version = 0;          // 1 or 2
    uint64_t covered_seq = 0; // 0 for version 1 or no file
    uint64_t keys = 0;
    std::string error;
};

// Writes a snapshot of all four stores to a temp file, fflush + fsync,
// renames it over respstore.rdb, then fsyncs the directory so the rename
// itself is durable. Returns false (with a message) on any failure, leaving
// the previous respstore.rdb untouched. Does not exit and does not touch the
// AOF: the caller decides what to do with the result (see persistence.h).
bool rdb_save(uint64_t covered_seq, std::string &err);

// Same bytes as rdb_save would write, built in memory (used to send a full
// snapshot to a replica).
std::string rdb_serialize(uint64_t covered_seq);

// Loads respstore.rdb if present.
RdbLoadResult rdb_load();

// Checks the magic and the CRC of an in-memory image without loading it, so
// a replica can reject a damaged transfer before clearing its dataset.
bool rdb_check_image(const std::string &image, std::string &err);

// Loads a snapshot image held in memory (from a replication master).
RdbLoadResult rdb_load_from_memory(const std::string &image);

// Path of the snapshot file, relative to the data directory.
extern const char *const kRdbPath;
