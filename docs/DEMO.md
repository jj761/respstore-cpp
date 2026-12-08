# Replication demo

A leader and a follower on one machine, driven with the stock `redis-cli`. Every output below was captured from a real run (the PTTL value is shortened because it depends on timing, and the replication id is random).

Build first (`cmake -S . -B build && cmake --build build -j`), then use two terminals, or run the servers in the background as here.

## 1. Start a leader and write some data

```sh
mkdir -p /tmp/leader /tmp/follower
./build/respstore --port 6380 --dir /tmp/leader &
```

```text
$ redis-cli -p 6380 SET user:1 ada
OK
$ redis-cli -p 6380 HSET profile:1 lang cpp editor vim
(integer) 2
$ redis-cli -p 6380 ZADD board 120 alice 95 bob
(integer) 2
$ redis-cli -p 6380 SET session:9 token PX 600000
OK
```

## 2. Start a follower

```sh
./build/respstore --port 6381 --dir /tmp/follower --replicaof 127.0.0.1 6380 &
```

The follower connects, performs the handshake (`PING`, `REPLCONF listening-port`, `PSYNC ? -1`), receives a snapshot and loads it. Existing data, including the TTL, is there:

```text
$ redis-cli -p 6381 GET user:1
"ada"
$ redis-cli -p 6381 HGETALL profile:1
1) "lang"
2) "cpp"
3) "editor"
4) "vim"
$ redis-cli -p 6381 ZRANGE board 0 -1 WITHSCORES
1) "bob"
2) "95"
3) "alice"
4) "120"
$ redis-cli -p 6381 PTTL session:9
(integer) 59xxxx
```

## 3. Writes stream to the follower

```text
$ redis-cli -p 6380 INCR visits
(integer) 1
$ redis-cli -p 6380 LPUSH queue job1 job2
(integer) 2
$ redis-cli -p 6381 GET visits
"1"
$ redis-cli -p 6381 LRANGE queue 0 -1
1) "job2"
2) "job1"
```

## 4. The follower is read-only

```text
$ redis-cli -p 6381 SET user:1 eve
(error) READONLY You can't write against a read only replica.
```

## 5. Roles and offsets

The offset counts bytes of the replication stream. The follower acknowledges its offset once a second.

```text
$ redis-cli -p 6380 ROLE
1) "master"
2) (integer) 100
3) 1) 1) "127.0.0.1"
      2) "6381"
      3) "100"
$ redis-cli -p 6381 ROLE
1) "slave"
2) "127.0.0.1"
3) (integer) 6380
4) "connected"
5) (integer) 100
$ redis-cli -p 6380 INFO replication
# Replication
role:master
connected_slaves:1
slave0:ip=127.0.0.1,port=6381,state=online,offset=100,lag=0
master_replid:8fea3f136bebad9adf325e194df67e389e904705
master_repl_offset:100
```

## 6. Kill the follower, keep writing, restart it

```sh
kill -9 %2        # the follower
```

```text
$ redis-cli -p 6380 SET written:while-down yes
OK
```

```sh
./build/respstore --port 6381 --dir /tmp/follower --replicaof 127.0.0.1 6380 &
```

```text
$ redis-cli -p 6381 GET written:while-down
"yes"
```

The restarted follower first recovers its own data from disk, then resynchronizes with the leader (every reconnect is a full resync).

## 7. Promote the follower

```text
$ redis-cli -p 6381 REPLICAOF NO ONE
OK
$ redis-cli -p 6381 SET user:1 eve
OK
$ redis-cli -p 6381 ROLE
1) "master"
2) (integer) 128
3) (empty array)
```

## Follower log for the whole session

```text
replication: now a replica of 127.0.0.1:6380
respstore 1.0.0 listening on port 6381
replication: connecting to master 127.0.0.1:6380
replication: full sync done, 4 keys loaded
loaded snapshot v2: 4 keys, covers AOF segments <= 1
replayed 1 AOF segment(s) in 0.3 ms
replication: now a replica of 127.0.0.1:6380
respstore 1.0.0 listening on port 6381
replication: connecting to master 127.0.0.1:6380
replication: full sync done, 7 keys loaded
replication: promoted to master
respstore shutting down (signal received)
```

The same scenarios, and more (leader crash, failed commands not propagated), are automated in `tests/test_integration_replication.cpp`.
