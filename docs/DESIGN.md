# respstore design

This document explains how respstore works and why it is built the way it is. Bug IDs (F1 to F23) refer to [BUGS.md](BUGS.md).

## 1. Architecture

respstore is a single-threaded, event-driven server. One `epoll` loop owns everything: the listening socket, every client socket, a 100 ms `timerfd`, the four data stores, the AOF, and the replication links. There are no locks because there is no shared state between threads.

```
            +--------------------------- Server (epoll loop) ---------------------------+
 clients -> | read_input -> try_parse_one_command -> execute_command -> handler          |
            |                                                    |                      |
            |                                    CommandContext (what changed, how)     |
            |                                                    v                      |
            |                                     record_write(argv) --+--> AOF segment |
            |                                                          +--> replicas    |
            | flush_output <- write_buffer (reply)                                      |
            +---------------------------------------------------------------------------+
 timer (100 ms): active expiry, BGSAVE child reaping, everysec fsync, replication heartbeat/reconnect
```

Source map:

| File | Role |
|---|---|
| `src/server.*` | Event loop, accept, per-client read/parse/execute/flush, limits, timer |
| `src/resp_parser.*` | RESP2 and inline command parsing; reply encoding |
| `src/command_dispatch.*` | Command table, handlers, `record_write` (the single write funnel) |
| `src/datastore/*` | `KeyedStore<Entry>` (keyspace + TTL), string, hash, list and sorted-set stores |
| `src/skiplist.*` | Ordered index for sorted sets |
| `src/aof.*` | Segmented append-only file |
| `src/rdb.*` | Snapshot format (version 2), file and in-memory |
| `src/persistence.*` | SAVE, BGSAVE and startup ordering |
| `src/replication.*` | Leader and follower sides of replication |

## 2. Network path

Each client has a `read_buffer` and a `write_buffer`. A readable event reads at most 1 MB (fairness: `epoll` is level-triggered, so the remainder is reported again after other clients had their turn), parses as many complete commands as are buffered, executes them, and tries to send the replies.

Replies are never dropped. Whatever the kernel does not accept stays in `write_buffer`, and the client is registered for `EPOLLOUT` until it drains (F2). Two limits protect the server from slow or malicious clients:

- Soft limit, 64 MB of pending output: the server stops executing that client's commands and stops reading from its socket. TCP flow control then pushes back on the client. This is backpressure, not an error.
- Hard limit, 1 GB: the client is disconnected. It must be larger than the soft limit plus the largest legal reply (a 512 MB string).

A client whose unparsed input exceeds 1 GB is disconnected, and an inline line longer than 64 KB is a protocol error. A peer that half-closes still receives replies to what it sent. Protocol errors are reported, then the connection is closed, as Redis does. `SIGPIPE` is ignored and every send uses `MSG_NOSIGNAL`. `SIGTERM` and `SIGINT` make the loop exit cleanly.

The parser accepts RESP arrays and inline commands (`PING`, `SET k "a b"`) with Redis's quoting rules, so `telnet` and `nc` work (F16). Inline commands are accepted only from clients: the AOF replayer and the replication link parse RESP arrays only, so a corrupt line is reported as damage instead of being executed (F20).

Parsing is incremental and never copies a command twice. `parse_cursor` marks where the unparsed bytes begin; each parsed command advances it, and the consumed prefix is erased once, when the parser runs out of complete commands. A partial command at the end of the buffer is simply re-examined when more bytes arrive. The first version erased the prefix after every command, which made a pipeline of P commands cost O(P^2) in `memmove` (F19; measured in the README).

## 3. Keyspace and types

There are four stores (string, hash, list, sorted set), each a `std::unordered_map` behind a common base class, `KeyedStore<Entry>`, which owns the keyspace and TTL behavior (exists, del, expire, ttl, iteration, active expiry). Before that base existed, the four copies of this logic had drifted apart.

Invariant: a key lives in at most one store. Every type-specific command checks the key's type and replies `WRONGTYPE` on a mismatch; `SET` and `MSET` remove a key of another type before writing (F6). With that invariant, `DEL`, `EXISTS`, `TYPE`, `TTL` and `EXPIRE` are correct by construction: the first store that has the key is the only one. The invariant is checked after every step of a model-based randomized test (20 seeds of 100,000 commands) and the behavior is compared against real Redis by `scripts/differential_test.py`.

Sorted sets pair a hash map (member to score) with a skiplist ordered by (score, member). The skiplist uses one shared xorshift generator and grows its header on demand; embedding a `std::mt19937` and a 32-level header in every set cost about 6 KB per one-member set (F8).

## 4. Expiry

In memory, a deadline is an `int64_t` millisecond value on `steady_clock`, so wall-clock adjustments cannot expire or resurrect keys. Every addition saturates instead of overflowing (F4). On disk and on the wire, deadlines are absolute wall-clock milliseconds (`SET k v PXAT <ms>`, `PEXPIREAT`), because a steady-clock value means nothing after a restart or on another machine.

Relative commands are rewritten into absolute form when they are logged. `SET k v EX 10` is stored as `SET k v PXAT <now+10000>` in one record (F9), and `EXPIRE` as `PEXPIREAT`. Replaying the log later, or on a follower, therefore gives the same deadline instead of restarting the timer.

Keys expire in two ways:

- Lazily: any lookup that finds an expired entry erases it.
- Actively: on every 100 ms tick each store sweeps a bounded slice of its hash table (2,000 entries), resuming where the last sweep stopped. Like Redis, it repeats while more than a quarter of what it examined had expired, with a 5 ms cap per tick, so a burst of expirations is reclaimed quickly without stalling the loop. Without this, keys that nobody reads again would stay in memory forever.

`TTL` rounds to the nearest second, as Redis does (F15).

## 5. Persistence

### Segmented AOF plus a snapshot that knows what it covers

The AOF is a sequence of numbered files, `respstore.aof.000001`, `000002`, and so on. Every write goes to the newest segment. A snapshot (`respstore.rdb`, format version 2) stores, in its header, `covered_seq`: the highest segment number whose effects it already contains. Everything about crash safety follows from three ordering rules:

- SAVE: close the current segment and open the next one (`covered = aof_rotate()`); write the snapshot with `covered` to a temp file; fsync it; rename it over `respstore.rdb`; fsync the directory; only then delete segments `<= covered`.
- BGSAVE: rotate in the parent, then `fork()`. The child only writes the snapshot (it never touches the AOF). Every write that arrives while the child runs lands in segment `covered + 1`. The parent reaps the child from the timer and deletes old segments only if the child succeeded.
- Startup: load the snapshot (gives `covered_seq`), delete segments `<= covered_seq` left over from an interrupted cleanup, replay the rest in order, open a new segment.

Why this is exactly-once: at any instant, the files on disk are a snapshot with some `covered_seq = N` plus segments numbered either `<= N` (already inside the snapshot, skipped) or `> N` (not inside it, replayed). A crash between any two steps leaves one of those two cases for every segment, so no write is lost (the old BGSAVE truncated the shared AOF, F1) and none is applied twice (the old SAVE could replay an AOF on top of a snapshot that already contained it, F12). A randomized test kills the server with `SIGKILL` at random moments during writes, saves and background saves, restarts it, and checks that every acknowledged write is present exactly once; three crash hooks force the dangerous interleavings deterministically.

### Durability policy

`--appendfsync` chooses when the AOF is fsynced:

| Policy | When | What a power loss can lose |
|---|---|---|
| `always` (default) | `fdatasync` before the reply is sent, one per event-loop pass | Nothing that was acknowledged |
| `everysec` | From the timer, once a second | Up to about one second of writes |
| `no` | Left to the operating system | Whatever the OS had not written back |

Records are buffered: `aof_log` encodes the record straight into an in-memory buffer (no temporary string, and length headers formatted with `std::to_chars` rather than `snprintf`, F23), and `aof_write_pending()` passes the whole buffer to `write()` before any reply is sent (`flush_output` calls it first), at the end of every event-loop pass, and before any fsync, rotation or close. No reply leaves before its record has reached the kernel, so a process crash loses nothing acknowledged under any policy, and a pipeline of 16 writes costs one `write()` instead of 16. The first version wrote each record as it was logged (F22).

Group commit under `always`: a handler only logs its record; `aof_log` notes that an fsync is owed. While one is owed, `service_client` does not send replies and marks the connection dirty instead. At the end of the event-loop pass, `after_events()` performs one `fdatasync` for every write of the pass, then sends the held replies (and the replication stream). The guarantee is unchanged, since no reply to a write leaves before the write is on disk, but 50 clients writing at once cost one disk flush instead of 50, and a pipeline of 16 writes costs one instead of 16. The first version fsynced inside `aof_log` for every record (F21).

Renames, segment creation and segment deletion are followed by an fsync of the directory, so the file system operations themselves survive a power loss (F17).

### Damage handling

A power loss in the middle of an append leaves a torn final record. With `--aof-load-truncated yes` (default) the torn tail of the last segment is truncated with a warning; damage anywhere else, or in an older segment, stops the server with a clear message (F10). Snapshots end with a CRC32 that is verified before any key is loaded, and every length field is checked against the bytes remaining, so a corrupt file cannot make the loader allocate gigabytes (F18).

### The write funnel

Handlers do not log anything themselves. Each reports through a `CommandContext` whether it changed the dataset and, if needed, the canonical records to log. `execute_command` passes exactly those to `record_write()`, the single function that appends to the AOF, counts changes for `INFO`, and feeds replication. Failed commands (wrong arity, wrong type, not an integer) and no-op writes (DEL of a missing key, SET NX on an existing key) never reach the log or the followers (F11).

## 6. Replication

Asynchronous leader-follower replication with full resynchronization, using the Redis wire protocol so that `redis-cli` can drive it.

```
follower                                   leader
   | PING                                    |
   |---------------------------------------->| +PONG
   | REPLCONF listening-port <port>          |
   |---------------------------------------->| +OK
   | PSYNC ? -1                              |
   |---------------------------------------->| snapshot built in memory, queued, replica registered
   |<----------------------------------------| +FULLRESYNC <replid> <offset>
   |<----------------------------------------| $<len>\r\n<snapshot bytes>
   |<----------------------------------------| every later write (as record_write emits it), PING every second
   | REPLCONF ACK <offset>                   |
   |---------------------------------------->| (once a second and after each PING)
```

Ordering: the leader builds the snapshot, appends it to the replica's output buffer, and adds the replica to the fan-out set inside one command handler. The server is single-threaded, so no write can happen between "snapshot taken" and "replica receives every later write". Building the snapshot blocks the leader for a time proportional to the dataset, like SAVE.

Follower side:

- The link is an ordinary entry in the client table, marked `is_master_link`. During the handshake its bytes are parsed by the replication state machine (they arrive in arbitrary fragments). When the snapshot is complete its CRC is checked, any running BGSAVE is stopped, the stores are cleared and loaded, and SAVE runs so the follower's own AOF and snapshot describe the new dataset. From then on the normal parser runs on the link and the follower executes the stream like a client whose replies are discarded. Those writes go through `record_write`, so the follower stays durable on its own.
- Writes from other clients get `-READONLY`. Reads are served throughout, including while the link is down.
- If the link fails, the follower retries once a second; each reconnect is a full resync. A link with no data for 60 seconds is dropped.
- `REPLICAOF NO ONE` promotes the follower: it keeps its data, starts a new replication id and accepts writes.

Leader side: a replica more than 256 MB behind (beyond its initial snapshot) is dropped; it reconnects and resyncs. `ROLE` and `INFO replication` report roles, link state, offsets (bytes of the stream) and per-replica acknowledged offsets and lag.

Deadlines travel in absolute form, so leader and follower expire the same keys as long as their clocks are roughly synchronized. Lazy and active expiry are not propagated as DEL; divergence is only observable with clock skew.

Tests R1 to R8 and R10 (`tests/test_integration_replication.cpp`) run two real processes each: streaming of all four types, initial sync with TTLs, read-only follower, TTL propagation, `kill -9` of the follower and of the leader with automatic recovery, promotion, failed and no-op commands not being propagated (checked on the wire), and ROLE/INFO. They pass 20 consecutive runs.

## 7. Testing

| Layer | What |
|---|---|
| Unit | Parser (including byte-by-byte splits), each store, skiplist, TTL edge cases, every command against Redis's exact replies, snapshot image identity |
| Model-based | 20 seeds x 100,000 random commands compared with a reference model, invariant checked after every step |
| Differential | `scripts/differential_test.py` replays random command streams against real `redis-server` and compares every reply (CI runs 3 seeds) |
| Integration | Real server processes: network limits and fairness, persistence and crash points, AOF contents, replication, redis-cli and redis-benchmark |
| Crash | Randomized `SIGKILL` during writes, SAVE and BGSAVE, then a check that every acknowledged write survived exactly once |

CI builds Release and Debug and runs the whole suite under AddressSanitizer and UndefinedBehaviorSanitizer.

## 8. Tradeoffs and non-goals

- Single-threaded: simple and lock-free, but one core. Large commands (KEYS, SAVE, a full sync snapshot) block other clients while they run.
- No partial resync (no backlog), no replica of a replica, no WAIT, no automatic failover, no authentication or TLS.
- One database (`SELECT 0` only). No pub/sub, transactions, scripting, cluster or eviction policies.
- KEYS is a linear scan, as in Redis.
- The snapshot format is little-endian raw integers (x86-64 assumption) without compression.
- `INFO keyspace` counts keys with a TTL by scanning; it is not meant for hot paths.
