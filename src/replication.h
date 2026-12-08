#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct ClientConnection;

// ---------------------------------------------------------------------------
// Leader-follower replication (WP5).
//
// Asynchronous, one leader and any number of followers, full resync only.
// The wire protocol follows Redis closely enough that redis-cli can drive it:
//
//   follower -> leader:  PING                         <- +PONG
//                        REPLCONF listening-port <p>  <- +OK
//                        PSYNC ? -1                   <- +FULLRESYNC <replid> <offset>
//                                                        $<len>\r\n<snapshot bytes>  (no trailing CRLF)
//   leader -> follower:  every later write, exactly as record_write() emits it,
//                        plus PING once a second
//   follower -> leader:  REPLCONF ACK <offset> once a second and after each PING
//
// Ordering argument: the leader builds the snapshot, queues it on the
// replica's output buffer and adds the replica to the fan-out set inside
// one command handler. The server is single-threaded, so no write can run
// between "snapshot taken" and "replica receives every later write".
//
// On the follower the link is an ordinary entry in the server's client
// table with is_master_link set. During the handshake the bytes are parsed
// here; once the snapshot is loaded the normal command parser takes over
// and the follower executes the stream like any client, with replies
// discarded. Its own writes still go through record_write(), so the
// follower's AOF and snapshot stay correct for its own restarts.
//
// Offsets count bytes of the propagated stream (writes and PINGs) since the
// current replication id was created. They exist for monitoring (lag), not
// for partial resync, which is not implemented.
// ---------------------------------------------------------------------------

// Creates the replication id. Called once at startup.
void replication_init();

// Becomes a follower of host:port (REPLICAOF host port, --replicaof). Drops
// any current master link and any replicas. The connection is made from the
// next timer tick.
void replication_set_master(const std::string &host, int port);

// REPLICAOF NO ONE: drop the link, keep the data, accept writes again.
void replication_promote();

bool replication_is_follower();

// --- Leader side -------------------------------------------------------------

// Fans one write out to every replica. Called from record_write().
void replication_feed(const std::vector<std::string> &argv);

// PSYNC: queue +FULLRESYNC and the snapshot on conn, then register it as a
// replica.
void replication_handle_psync(ClientConnection &conn, const std::vector<std::string> &args);

// REPLCONF listening-port / capa / ACK.
void replication_handle_replconf(ClientConnection &conn, const std::vector<std::string> &args);

// The server closed `fd` (any connection). Cleans up replica or link state.
void replication_on_close(int fd);

// Output allowed to pile up for one replica beyond its initial snapshot
// before the leader drops it (it will reconnect and resync).
constexpr size_t kReplicaOutputLimit = 256ULL * 1024 * 1024;

// True if this replica connection has fallen too far behind.
bool replication_replica_over_limit(const ClientConnection &conn);

// --- Follower side -----------------------------------------------------------

// True while the master link is connecting, handshaking or receiving the
// snapshot (its bytes are not commands yet).
bool replication_link_in_handshake(const ClientConnection &conn);

// True while waiting for a non-blocking connect() to finish.
bool replication_link_connecting(const ClientConnection &conn);

// Advances the handshake with whatever arrived. Returns false if the link
// must be closed (error reply, bad snapshot, peer gone).
bool replication_handshake_step(ClientConnection &conn, unsigned events);

// After the follower executed one command from the master: count its bytes
// and answer a PING with an ACK.
void replication_note_applied(ClientConnection &conn, size_t bytes, bool was_ping);

// --- Timer -------------------------------------------------------------------

// Called on every timer tick (100 ms): reconnects, heartbeats, timeouts.
void replication_cron();

// --- Introspection -----------------------------------------------------------

void replication_role_reply(ClientConnection &conn);
std::string replication_info_section();
