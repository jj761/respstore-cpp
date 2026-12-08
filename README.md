# respstore-cpp

[![CI](https://github.com/jj761/respstore-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/jj761/respstore-cpp/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A Redis-compatible in-memory key-value store written from scratch in C++17: an epoll event loop, the RESP2 protocol, four data types, crash-safe persistence and leader-follower replication.

## What it is

respstore is an educational reimplementation of the core of Redis. It speaks the Redis wire protocol, so the stock `redis-cli` and `redis-benchmark` work against it unchanged, and its replies are checked byte for byte against a real Redis 7 server by a differential test.

Scope, stated honestly:

- It is single-threaded, like the Redis command path. One core, no locks.
- It implements a subset of Redis: the 57 commands listed below, one database, no authentication, no pub/sub, no transactions, no scripting, no cluster.
- It is about 6,700 lines of C++ in `src/` and 5,300 lines of tests. Every claim in this README is backed by a test or a measurement in the repository; where something is not tested, this file says so.

## Features

- Strings, hashes, lists and sorted sets. A key holds one type; commands on the wrong type reply `WRONGTYPE`, as in Redis.
- Key expiry with millisecond precision, lazy and active, stable across restarts and replication.
- Durable persistence: a segmented append-only file with three fsync policies, plus point-in-time snapshots taken in the foreground (`SAVE`) or in a forked child (`BGSAVE`). Recovery after a crash applies every acknowledged write exactly once.
- Asynchronous leader-follower replication with full resynchronization, read-only followers, automatic reconnect and promotion.
- Inline commands, so `telnet` and `nc` work. Pipelining in linear time.
- Operability: `--bind` (default 127.0.0.1), `--maxclients`, output-buffer backpressure and limits, a query-buffer limit, `INFO` sections (server, clients, memory, persistence, stats, replication, keyspace), clean shutdown on SIGTERM.

### Commands

The list below is checked by `tests/test_commands.cpp` against the server's command table, in both directions, so it cannot go stale.

<!-- commands -->
| Group | Commands |
|---|---|
| Strings | `SET` (EX, PX, EXAT, PXAT, KEEPTTL, NX, XX), `GET`, `MSET`, `MGET`, `INCR`, `DECR`, `INCRBY`, `DECRBY`, `APPEND`, `STRLEN` |
| Hashes | `HSET`, `HGET`, `HDEL`, `HGETALL`, `HEXISTS`, `HLEN` |
| Lists | `LPUSH`, `RPUSH`, `LPOP`, `RPOP` (with count), `LRANGE`, `LLEN` |
| Sorted sets | `ZADD`, `ZSCORE`, `ZRANK`, `ZINCRBY`, `ZRANGE` (WITHSCORES), `ZREM`, `ZCARD` |
| Keys and expiry | `DEL`, `EXISTS`, `TYPE`, `KEYS`, `EXPIRE`, `PEXPIRE`, `EXPIREAT`, `PEXPIREAT`, `TTL`, `PTTL`, `PERSIST` |
| Server | `PING`, `ECHO`, `INFO`, `DBSIZE`, `FLUSHALL`, `SELECT` (0 only), `QUIT`, `COMMAND`, `CONFIG` (GET only) |
| Persistence | `SAVE`, `BGSAVE`, `LASTSAVE` |
| Replication | `REPLICAOF`, `SLAVEOF`, `ROLE`, `PSYNC`, `REPLCONF` |
<!-- /commands -->

## Quick start

Requirements: Linux, a C++17 compiler (tested with g++ 13), CMake 3.16 or later. `redis-cli` is optional but convenient.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
mkdir -p /tmp/respstore-data
./build/respstore --dir /tmp/respstore-data      # listens on 127.0.0.1:6380
```

In another terminal:

```text
$ redis-cli -p 6380
127.0.0.1:6380> SET greeting hello EX 60
OK
127.0.0.1:6380> GET greeting
"hello"
127.0.0.1:6380> TTL greeting
(integer) 60
127.0.0.1:6380> HSET user:1 name ada lang cpp
(integer) 2
127.0.0.1:6380> ZADD board 120 alice 95 bob
(integer) 2
127.0.0.1:6380> ZRANGE board 0 -1 WITHSCORES
1) "bob"
2) "95"
3) "alice"
4) "120"
127.0.0.1:6380> LPUSH greeting x
(error) WRONGTYPE Operation against a key holding the wrong kind of value
```

A two-node replication walkthrough is in [docs/DEMO.md](docs/DEMO.md).

### Command-line flags

| Flag | Default | Meaning |
|---|---|---|
| `--port N` | 6380 | TCP port (a bare first argument is also read as the port) |
| `--bind ADDR` | 127.0.0.1 | IPv4 address to listen on; `0.0.0.0` for all interfaces |
| `--dir PATH` | current directory | Where the AOF segments and the snapshot live |
| `--appendfsync always\|everysec\|no` | always | When the AOF is fsynced (see Durability) |
| `--aof-load-truncated yes\|no` | yes | Truncate a torn final AOF record at startup instead of refusing to start |
| `--maxclients N` | 10000 | Further connections get `-ERR max number of clients reached` |
| `--replicaof HOST PORT` | none | Start as a follower of HOST:PORT |

## Architecture

```text
                  +------------------------- one thread, one epoll loop -------------------------+
 clients  ------> | accept -> read (<= 1 MB per event) -> parser (RESP + inline, pipelined)        |
 (redis-cli,      |                                          |                                    |
  benchmark,      |                                          v                                    |
  followers)      |                         dispatcher: command table (arity, key positions)      |
                  |                                          |                                    |
                  |                                          v                                    |
                  |        stores: string | hash | list | sorted set (skiplist + hash map)       |
                  |        (KeyedStore<Entry> base: keyspace, TTL, active-expiry cursor)          |
                  |                                          |                                    |
                  |                  record_write(argv): the only path for writes                 |
                  |                   |                      |                                    |
                  |        AOF segment N (fsync policy)   replica output buffers                  |
                  |                                                                               |
 <--------------- | reply -> write_buffer -> send (EPOLLOUT when the socket is full)              |
                  |                                                                               |
                  | timerfd every 100 ms: active expiry, everysec fsync, BGSAVE child reaping,    |
                  |                       replication PING / ACK / reconnect                      |
                  +-------------------------------------------------------------------------------+
                         fork() for BGSAVE: the child writes the snapshot and exits
```

The full walkthrough, file by file, is in [docs/DESIGN.md](docs/DESIGN.md).

## Design decisions and tradeoffs

**Single-threaded epoll.** All state belongs to one thread, so there are no locks and no data races, and each command is atomic for free. The loop is level-triggered: a client that sent a lot of data is read at most 1 MB per turn and the rest is reported again on the next `epoll_wait`, so one busy client cannot starve the others. The cost is one core: throughput is bounded by how fast a single thread can parse, execute and copy replies, and a long command (`KEYS`, `SAVE`, building a full-sync snapshot) blocks everyone while it runs.

**A hand-written skiplist with spans for sorted sets.** A sorted set needs both lookup by member and order by score. A hash map gives member to score in O(1); a skiplist ordered by (score, member) gives ordered range queries. Each forward pointer also stores its span, the number of nodes it skips, so `ZRANK` and `ZRANGE` by index add up spans on the way down and run in O(log n) instead of walking the list. A skiplist was chosen over a balanced tree because insertion and deletion need only local pointer changes, no rotations, and spans are easy to maintain.

**Lazy plus active expiry.** Any lookup that finds an expired key deletes it (lazy), but a key that is never read again would then live forever. So every 100 ms each store also sweeps a bounded slice of its table, resuming where it stopped, and repeats while more than a quarter of the sample had expired, capped at 5 ms per tick. Memory is reclaimed without stalling the loop.

**Steady clock in memory, wall clock on disk.** In memory a deadline is milliseconds on `steady_clock`, so an NTP step or a manual clock change cannot expire or resurrect keys. On disk and on the replication stream a deadline is absolute Unix milliseconds, because a steady-clock value means nothing after a restart or on another machine. Relative commands are rewritten when logged (`SET k v EX 10` is stored as `SET k v PXAT <ms>`, `EXPIRE` as `PEXPIREAT`), so replaying the log later does not restart the timer.

**A segmented AOF whose snapshot knows what it covers.** The AOF is numbered segments (`respstore.aof.000001`, ...). A snapshot is taken right after rotating to a fresh segment, and records in its header `covered_seq`, the last segment whose effects it contains. Startup loads the snapshot, skips segments `<= covered_seq`, and replays the rest. Old segments are deleted only after the new snapshot has been fsynced and renamed into place. At every instant each segment is either inside the snapshot (skipped) or not (replayed), so a crash at any step neither loses an acknowledged write nor applies one twice. The original design truncated a single AOF after the snapshot and could do both (F1, F12 in [docs/BUGS.md](docs/BUGS.md)).

**fork() for BGSAVE.** The child gets a copy-on-write image of the whole dataset at the instant of the fork, so it can serialize a consistent snapshot while the parent keeps serving writes. The parent rotates the AOF before forking, so every later write lands in a segment the snapshot does not claim to cover. The price: pages that the parent modifies while the child runs are copied, so a write-heavy workload during BGSAVE can come close to doubling memory, and `fork()` itself takes time proportional to the page tables of a large heap.

## Durability

The `--appendfsync` policy decides when a write reaches stable storage relative to the reply:

| Policy | fsync | Window of loss on power failure | Throughput cost |
|---|---|---|---|
| `always` (default) | `fdatasync` before any reply to a write is sent; all writes of one event-loop pass share one fsync (group commit) | None for acknowledged writes | One disk flush per loop pass (see Benchmarks) |
| `everysec` | Once a second, from the timer | About the last second of writes | Small |
| `no` | Left to the kernel | Whatever the kernel had not written back (by default up to about 30 s on Linux) | None |

Every record is passed to `write()` before its reply is sent (the records of a batch of pipelined commands in one call), so a process crash (`kill -9`, a segfault) loses nothing acknowledged under any policy; the policies differ only on power loss or a kernel crash.

What the tests prove:

- `tests/test_crash_recovery.cpp` kills the server with SIGKILL at random moments during writes, SAVE and BGSAVE, restarts it, and compares the recovered data with a model of every acknowledged write. CI runs 25 iterations; a 200-iteration run (seed 20261208) recovered all 1,685 acknowledged writes.
- `tests/test_integration_persistence.cpp` forces the dangerous interleavings with crash hooks (between snapshot rename and segment cleanup, during BGSAVE), and checks torn-tail truncation, damage in older segments, snapshot CRC failures and overlapping BGSAVE refusal.
- Not tested: real power loss. Directory fsyncs after rename, segment creation and deletion are in place (F17), but nothing in this repository can simulate a power cut.

## Replication

A follower connects with `--replicaof HOST PORT` or `REPLICAOF HOST PORT` and performs the Redis handshake: `PING`, `REPLCONF listening-port`, `PSYNC ? -1`. The leader replies `+FULLRESYNC <replid> <offset>`, sends a snapshot built in memory, and from then on streams every write exactly as it was appended to its own AOF. Leader and follower exchange `PING` and `REPLCONF ACK <offset>` once a second, so `ROLE` and `INFO replication` report link state, offsets and per-replica lag.

Consistency model: asynchronous. The leader replies to the client before the follower has the write, so a leader crash can lose writes that the follower never received. The follower applies writes in the leader's order, starting from a snapshot that is consistent with the stream (both are produced inside a single command on a single thread, so no write can fall between them). Followers reject writes with `-READONLY`, serve reads even while the link is down, and keep their own AOF and snapshot. `REPLICAOF NO ONE` promotes a follower.

Known limitations: every reconnect is a full resync (there is no backlog and no partial resync); no chained replicas, no `WAIT`, no automatic failover; keys expire independently on each node, so clock skew between machines can make a key disappear at slightly different times; a replica that falls more than 256 MB behind is disconnected and resyncs.

Tests R1 to R8 and R10 in `tests/test_integration_replication.cpp` start two real server processes each: streaming of all four types, initial sync with TTLs, read-only enforcement, TTL propagation, `kill -9` of the follower and of the leader with automatic recovery, promotion, failed and no-op commands not reaching the stream, and `ROLE`/`INFO`. They passed 20 consecutive runs.

## Testing

| Layer | What it covers |
|---|---|
| Unit | Parser (randomized byte splits of mixed RESP and inline pipelines), each store, skiplist ranks, TTL edge cases, snapshot images, every command's exact reply |
| Model-based | 20 seeds x 100,000 random commands against a reference model, with the one-type-per-key invariant checked after every step |
| Differential | `scripts/differential_test.py` sends the same random command stream to respstore and to a real `redis-server` and compares every reply (CI runs 3 seeds; 10 seeds x 20,000 commands matched Redis 7.0.15 locally) |
| Integration | Real processes over TCP: large replies and backpressure, client limits, persistence and crash hooks, AOF contents, replication, `redis-cli` and `redis-benchmark` |
| Crash | Randomized SIGKILL during writes, SAVE and BGSAVE |

Run them:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DRESPSTORE_SANITIZE=ON && cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

# Longer crash run
RESPSTORE_CRASH_ITERATIONS=200 ./build/test_crash_recovery

# Differential test against a real redis-server on PATH
python3 scripts/differential_test.py --respstore build/respstore --steps 20000 --seed 1
```

CI (GitHub Actions) runs the suite in Release and Debug, again under ASan and UBSan, and the differential test.

Bugs found in the original version, with their root causes, fixes and regression tests, are listed in [docs/BUGS.md](docs/BUGS.md).

## Benchmarks

All numbers come from one laptop: Intel i7-1255U, 6 logical CPUs, under WSL2 (kernel 6.6.87.2), against Redis 7.0.15 on the same machine. Both servers run with their append-only log on and the same fsync policy; Redis has RDB snapshots off. The client is the stock `redis-benchmark`: 50 connections, 64-byte values, random keys out of 100,000 (`-r 100000`), so every write does real work. Each cell is the median of 3 runs, and runs alternate between the two servers so that drift (turbo, heat, background load) hits both equally. Reproduce with `python3 benchmarks/bench.py`. Raw output, including the before and after runs below, is in [benchmarks/results.md](benchmarks/results.md). This matrix was measured before F22 and F23 (Optimizations 3 and 4 below); see Optimization 3 for why it has not been re-run yet.

Requests per second (ratio = respstore / Redis):

| fsync | pipeline | SET | GET | INCR | LPUSH | ZADD |
|---|---:|---|---|---|---|---|
| no | 1 | 30,455 / 29,274 (1.04) | 31,481 / 30,746 (1.02) | 24,894 / 28,027 (0.89) | 33,636 / 31,944 (1.05) | 25,634 / 24,534 (1.04) |
| no | 16 | 155,400 / 193,611 (0.80) | 262,467 / 246,305 (1.07) | 180,995 / 204,290 (0.89) | 215,517 / 161,681 (1.33) | 53,079 / 75,786 (0.70) |
| everysec | 1 | 27,666 / 29,351 (0.94) | 32,289 / 30,572 (1.06) | 32,410 / 26,038 (1.24) | 31,250 / 24,873 (1.26) | 19,699 / 24,534 (0.80) |
| everysec | 16 | 94,742 / 113,701 (0.83) | 193,611 / 132,275 (1.46) | 94,742 / 122,324 (0.77) | 128,123 / 138,026 (0.93) | 35,549 / 71,891 (0.49) |
| always | 1 | 2,156 / 2,216 (0.97) | 20,000 / 28,490 (0.70) | 2,435 / 2,116 (1.15) | 2,322 / 2,568 (0.90) | 2,208 / 2,010 (1.10) |
| always | 16 | 32,000 / 30,769 (1.04) | 357,143 / 173,913 (2.05) | 32,841 / 30,912 (1.06) | 43,011 / 37,244 (1.15) | 30,488 / 33,113 (0.92) |

How to read it:

- Without pipelining, both servers are bound by round trips and system calls, and respstore lands between 80% and 126% of Redis on every write and on GET outside the `always` rows.
- At pipeline depth 16 with `no` or `everysec`, Redis is ahead on most writes: respstore reaches 77 to 89% of Redis on SET and INCR, and 49 to 70% on ZADD into one large sorted set. Profiling found that most of the SET and INCR gap was one `write()` per logged command (F22, Optimization 3 below), and that encoding each AOF record cost more instructions than the rest of a SET (F23, Optimization 4). ZADD into a large sorted set is still behind; see "Still slower" below.
- With `always`, both servers are bound by the disk flush (about 2,000 writes per second without pipelining), and respstore matches Redis because both share one fsync among all the writes of an event-loop pass (see below).
- Treat differences under about 15% as noise. An earlier run of the matrix on the same day (before random keys and interleaving were added) differed from this one by more than that in several cells, for both servers. The GET cells in the `always` rows come from runs of well under a second and swing the most.

### Optimization 1: pipelined parsing went from quadratic to linear (F19)

Sweeping the pipeline depth (`benchmarks/pipeline_sweep.sh`, `appendfsync no`, fixed keys, median of 5 interleaved runs) showed respstore's GET throughput falling from about 1.2M to 300k requests per second between depth 128 and 2048, while Redis held steady. Under callgrind at depth 2048, 93.8% of all instructions were in `memmove`, called from `std::string::erase` in the parser: after every command it erased the consumed bytes from the front of the read buffer, so a pipeline of P commands moved O(P^2) bytes. The parser now advances a cursor and drops the consumed prefix once per batch.

| depth | SET before | SET after | GET before | GET after |
|---:|---:|---:|---:|---:|
| 1 | 32,723 | 33,596 | 37,054 | 34,831 |
| 16 | 267,023 | 205,023 | 431,034 | 578,035 |
| 128 | 267,738 | 365,965 | 1,215,806 | 1,126,761 |
| 2048 | 133,580 | 303,178 | 303,867 | 773,426 |

At depth 2048: 2.3x on SET and 2.5x on GET, and the callgrind cost fell from about 92,500 to 6,100 instructions per request (`memmove` from 93.8% to 8.4%). At depths 1 to 128 the differences are within run-to-run noise.

### Optimization 2: group commit for appendfsync always (F21)

The first full benchmark run showed respstore at about 100 writes per second with `always`, against about 2,300 for Redis. The code explained it: `aof_log` called `fdatasync` once per record, and a flush costs about 10 ms here. Redis instead does one fsync per event-loop iteration, before sending any of that iteration's replies. respstore now does the same: handlers only `write()` their record, replies are held while an fsync is owed, and `after_events()` performs one `fdatasync` for the whole pass before sending them. No reply to a write leaves before the write is durable, so the guarantee is unchanged. A test checks that 16 pipelined writes now cost 1 fsync instead of 16 and survive `kill -9`.

Same machine, same settings, 2,000 requests per test, median of 3 interleaved runs:

| pipeline | command | before | after | Redis (after run) |
|---:|---|---:|---:|---:|
| 1 | SET | 109 | 2,123 | 2,099 |
| 1 | INCR | 81 | 2,064 | 2,064 |
| 1 | LPUSH | 88 | 2,164 | 2,075 |
| 16 | SET | 98 | 18,349 | 19,231 |
| 16 | INCR | 98 | 20,833 | 20,408 |
| 16 | LPUSH | 110 | 20,619 | 26,316 |

20 to 25x without pipelining and about 190 to 210x at depth 16, where one fsync can now cover up to 800 writes (50 clients x 16).

### Optimization 3: one AOF write per batch instead of one per command (F22)

To find where the SET and INCR gap at pipeline 16 came from, both servers were profiled on the same workload: callgrind for user-space instructions, and the kernel's per-process counters (`/proc/<pid>/stat` for user and kernel CPU time, `/proc/<pid>/io` for system calls) for the rest, because `perf` is not available under this WSL2 kernel. respstore was not doing more user-space work than Redis: about 8,200 instructions per pipelined SET against about 10,500 for Redis, and equal or lower user CPU per request on SET and INCR. The difference was in the kernel. respstore made one `write()` to the AOF per logged command, 1.000 write calls per request against 0.065 for Redis (whose count includes its replies, since Redis answers with `write()` where respstore uses `send()`, which these counters do not include). Redis collects the records of an event-loop pass in a buffer and writes them once. GET, which logs nothing, had the same kernel time per request as Redis.

Now `aof_log` appends to a buffer, and the buffer is passed to `write()` in one call before the first reply of the batch is sent, at the end of every event-loop pass, and before any fsync, rotation or close. No reply leaves before its record has reached the kernel, so a process crash still loses nothing acknowledged. A test counts the server's write calls and checks that 16 pipelined SETs now cost 1 instead of 16.

CPU time and write calls per request (write calls counted by `/proc/<pid>/io`; Redis's include its replies), before and after, with Redis on the same runs (pipeline 16, 50 clients, random keys, 400,000 requests; median of 3 runs, alternating before, after and Redis):

| fsync | command | write calls before / after / Redis | kernel µs before / after / Redis | user µs before / after / Redis |
|---|---|---|---|---|
| no | SET | 1.000 / 0.062 / 0.065 | 2.12 / 1.32 / 1.18 | 2.98 / 2.67 / 3.40 |
| no | INCR | 1.000 / 0.062 / 0.065 | 1.93 / 1.18 / 0.80 | 2.12 / 2.02 / 2.35 |
| no | ZADD | 1.000 / 0.062 / 0.065 | 3.98 / 2.83 / 1.12 | 15.65 / 15.07 / 8.95 |
| everysec | SET | 1.000 / 0.062 / 0.065 | 2.20 / 1.85 / 1.12 | 3.17 / 2.77 / 3.60 |
| everysec | INCR | 1.000 / 0.062 / 0.065 | 1.98 / 1.23 / 1.38 | 2.38 / 2.17 / 3.08 |
| everysec | ZADD | 1.000 / 0.062 / 0.065 | 11.70 / 6.00 / 2.23 | 26.30 / 20.70 / 10.28 |

Kernel time per request fell in all 18 before and after pairs. Throughput could not be measured reliably on the evening of this change: a Docker workload with its own load generator was using 25 to 95% of the CPU inside the same WSL2 virtual machine, and `bench.py` results swung by more than 2x between runs for both servers, including on GET, which this change does not touch (raw output in [benchmarks/results.md](benchmarks/results.md)). The CPU times above are far less sensitive to that than requests per second. The matrix at the top of this section should be re-run on a quiet machine.

### Optimization 4: encoding AOF records without temporaries or snprintf (F23)

The callgrind profile taken for F22 showed `aof_log` at 40% of all user-space instructions of a pipelined SET: about 3,400 instructions to encode one record of three short arguments. The encoder built each argument from temporary strings, several allocations per argument. The allocation-free encoder already used for replies was not much cheaper: it formatted each length header (`*3`, `$64`) with `snprintf`, about 480 instructions per call, so moving the AOF to it alone only took SET from 8,319 to 8,122 instructions. Records are now encoded straight into the AOF buffer, and length headers are formatted with `std::to_chars`. The reply encoders `send_bulk` and `send_array` share these helpers. `aof_log` now costs about 950 instructions per SET record.

User-space instructions per request, measured with `benchmarks/callgrind_per_request.sh` (200,000 requests, 50 clients, pipeline 16, random keys, appendfsync no; startup subtracted). Instruction counts do not depend on other load on the machine; repeated runs agreed within 0.2%.

| command | before | after | Redis 7.0.15, same workload |
|---|---:|---:|---:|
| SET | 8,319 | 5,885 | about 10,500 |
| INCR | 4,945 | 3,618 | not measured |
| ZADD | 10,034 | 7,306 | about 12,700 |

SET, INCR and ZADD each run about 27 to 29% fewer instructions. Fewer instructions is not the same as more requests per second, and the throughput effect has not been measured yet, for the reason given under Optimization 3.

### Still slower: ZADD into a large sorted set

ZADD into one sorted set that grows to about 86,500 members (`-r 100000`) is where respstore stays furthest behind Redis, and neither fix above changes that much. What the measurements show:

- It is not the instruction count. respstore runs fewer instructions per ZADD than Redis: 7,306 after F23, against about 12,700.
- It depends on the size of the set. With about 1,000 members, respstore used less user CPU per ZADD than Redis (median 1.30 against 2.05 µs); with about 86,500 members it used more (8.85 against 3.55 µs). These are medians of 3 interleaved runs taken while the machine was still partly busy, so single runs vary widely. Earlier runs under heavier load (build before F22) showed the same shape: about the same user CPU as Redis with 1,000 members, about twice as much with 86,500.
- respstore's sorted set takes about twice the memory. The server grew by 259 bytes per member, against about 138 for Redis: 21.9 MB against 11.5 to 11.9 MB for the whole set, on a CPU with a 12 MB last-level cache. Under callgrind's cache simulation, respstore had about 3.5 last-level cache read misses per ZADD inside the event loop, against about 0.33 for Redis over its whole run.

This points at memory access rather than computation, but the profile cannot say which part of the data structure costs the time: callgrind does not model the TLB or real miss latency, and `perf` is not available here. So no cause is claimed. Two layout differences are worth testing next: each skiplist node keeps its level array in a separate `std::vector` allocation, where Redis stores the levels inside the node, and every member is stored twice (in the skiplist node and in the hash map node), where Redis shares one string between the two.

## Known limitations and non-goals

- One thread, so one core. Long commands block other clients.
- One database (`SELECT 0` only). No pub/sub, transactions (`MULTI`), Lua scripting, cluster mode, eviction policies (`maxmemory`), ACLs or TLS.
- `CONFIG` is read-only; settings are command-line flags.
- Replication is full-resync only; see Replication.
- The snapshot format writes integers in host byte order and assumes a little-endian machine; it is not compatible with Redis RDB files.
- Commands accept the options listed above, not every option Redis has (for example `ZADD` has no `NX`/`GT`/`CH` flags).

## Roadmap

- Partial resynchronization with a replication backlog, so a short disconnect does not cost a full snapshot.
- Hash-slot sharding as a step toward cluster mode.
- More types and commands: sets, streams, `SCAN`, `MULTI`/`EXEC`.
- Multithreaded I/O: parse and write replies on worker threads while command execution stays on one thread, as Redis 6 does.

## License

MIT. See [LICENSE](LICENSE).
