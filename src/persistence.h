#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>

// ---------------------------------------------------------------------------
// Persistence orchestration (WP2): ties the segmented AOF (aof.h) and the
// snapshot (rdb.h) together. All the ordering rules that make recovery
// exactly-once live here, in one place:
//
//   SAVE:    covered = aof_rotate()      -- new writes now go to covered+1
//            rdb_save(covered)           -- snapshot says "I include <= covered"
//            delete segments <= covered  -- only after the rename is durable
//
//   BGSAVE:  covered = aof_rotate(); fork()
//            child:  rdb_save(covered); _exit(0 or 1)   (never touches the AOF)
//            parent: keeps serving; the timer reaps the child and, only on
//                    success, deletes segments <= covered
//
//   Startup: load snapshot -> covered_seq; delete segments <= covered_seq;
//            replay segments > covered_seq in order; open a new segment.
//
// A crash at any instant leaves a snapshot with covered_seq N plus segments
// that are either already inside it (<= N, skipped) or not (> N, replayed),
// so every acknowledged write is applied exactly once.
// ---------------------------------------------------------------------------

// Loads the snapshot and replays the AOF. Returns false with a message on
// any problem that must stop the server from starting.
bool persistence_startup(std::string &err);

// SAVE. Blocks until the snapshot is durable.
bool persistence_save(std::string &err);

// BGSAVE. Returns once the child is forked.
bool persistence_bgsave_start(std::string &err);

// Called from the server timer: reaps a finished BGSAVE child and applies
// its result.
void persistence_poll_child();

bool persistence_bgsave_in_progress();

// Called on graceful shutdown: stops any BGSAVE child and closes the AOF.
void persistence_shutdown();

// Kills a running BGSAVE child and discards its result (AOF segments are
// kept). Used by a replica before it replaces its dataset with a snapshot
// from its master: the child's snapshot would describe the old dataset.
void persistence_abort_bgsave();

struct PersistenceInfo
{
    bool bgsave_in_progress = false;
    long long last_save_time = 0; // unix seconds of the last successful save
    bool last_bgsave_ok = true;
    long long changes_since_last_save = 0;
    uint64_t aof_current_seq = 0;
    uint64_t aof_current_size = 0;
    uint64_t snapshot_covered_seq = 0;
};
PersistenceInfo persistence_info();

// Counts a write for INFO's rdb_changes_since_last_save.
void persistence_note_write();

// TEST-ONLY crash injection. If the environment variable RESPSTORE_CRASH_AT
// equals `point`, the process exits immediately with status 99 (or, for
// "child_fail", the BGSAVE child exits with 1 before saving). Points:
//   after_rdb_rename       snapshot renamed into place, segments not deleted
//   before_segment_delete  BGSAVE succeeded, parent about to delete segments
//   child_fail             BGSAVE child fails without writing anything
// The variable is read once; with it unset this costs one branch.
void crash_hook(const char *point);
