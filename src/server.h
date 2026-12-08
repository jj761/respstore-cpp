#pragma once

#include "resp_parser.h"

#include <cstdint>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

// Server: owns the epoll event loop, the listening socket, one timerfd for
// periodic tasks (active expiry, BGSAVE child polling, replication
// heartbeats), and the set of currently-connected clients.
//
// Single-threaded, single event loop -- consistent with the already-decided
// concurrency model (see g_string_store comment in command_dispatch.cpp).
class Server
{
public:
    explicit Server(int port);
    ~Server();

    // Real entry point. Processes events until SIGTERM/SIGINT is received
    // (see install_signal_handlers), then returns 0. Returns non-zero only on
    // a fatal setup error (bind/listen/epoll_create failure).
    int run();

    // TEST-ONLY. Runs the event loop until at least tick_target timer
    // ticks have fired, then returns. Used by the Phase 3 regression test
    // to verify the timer keeps firing with zero connected clients, without
    // relying on a separate thread to interrupt epoll_wait.
    void run_for_testing(long tick_target);

    long timer_tick_count() const { return timer_tick_count_; }

    // The port actually bound. Equal to the constructor argument, except
    // when that was 0 (kernel-chosen ephemeral port, used by tests), in
    // which case this reports the real port once the socket is bound.
    int port() const { return port_; }

    // Closes every fd this process holds open for networking/eventing --
    // epoll_fd_, timer_fd_, listen_fd_, and every currently-connected
    // client fd. Meant to be called immediately after fork(), in the
    // BGSAVE child only: the child inherits all of these (a forked child
    // shares the parent's open fd table) and does no networking of its
    // own, so holding any of them open would be at best a leak until
    // child exit, at worst actively wrong if something tried to read/
    // write through them.
    void close_fds_for_fork_child();

    size_t client_count() const { return clients_.size(); }

    // --- Used by replication.cpp ---------------------------------------------
    // Looks up a connection by fd (nullptr if gone).
    ClientConnection *find_client(int fd);
    // Its output buffer grew outside its own event (a replica receiving the
    // write stream, the master link receiving an ACK): flush it at the end
    // of this event-loop pass.
    void mark_dirty(int fd);
    // Closes the connection at the end of this pass. Used when the code that
    // decides to close may be running inside another connection's handler.
    void close_later(int fd);
    // Registers an outgoing, already non-blocking socket (the follower's link
    // to its master) in the client table.
    bool add_connection(int fd, bool master_link);

    // Output-buffer limits (WP1). Past the soft limit the server stops
    // executing further commands from that client until its pending output
    // drains (backpressure: a client that pipelines faster than it reads
    // cannot make the server buffer unbounded replies). Past the hard limit
    // the client is disconnected. The hard limit must exceed the soft limit
    // plus the largest single reply (a 512 MB bulk string), otherwise a
    // legitimate GET of a maximum-size value would be killed.
    static constexpr size_t kOutputSoftLimit = 64ULL * 1024 * 1024;
    static constexpr size_t kOutputHardLimit = 1024ULL * 1024 * 1024;

    // Fairness cap: bytes read from one client per readable event. epoll is
    // level-triggered, so leftover bytes are reported again on the next
    // epoll_wait, after other ready clients had their turn.
    static constexpr size_t kMaxReadPerEvent = 1024 * 1024;

private:
    bool setup();
    bool setup_listen_socket();
    bool setup_timer();
    void event_loop(long max_ticks); // max_ticks < 0 means run until a shutdown signal
    void accept_new_connection();
    void handle_client_event(int fd, uint32_t events);
    void handle_timer_tick();
    void active_expire_cycle();
    void close_client(int fd);
    void after_events(); // deferred closes and dirty flushes

    // Per-client I/O steps. Each returns false if the client was closed
    // (the ClientConnection reference is then dangling and must not be used).
    bool read_input(ClientConnection &conn);
    bool process_commands(ClientConnection &conn); // true if stopped by the soft limit
    bool flush_output(ClientConnection &conn);
    bool service_client(ClientConnection &conn);
    void update_interest(ClientConnection &conn);

    int port_;
    int listen_fd_ = -1;
    int timer_fd_ = -1;
    int epoll_fd_ = -1;
    long timer_tick_count_ = 0;

    std::unordered_map<int, ClientConnection> clients_;
    std::vector<int> dirty_;
    std::vector<int> to_close_;
};

// Ignores SIGPIPE (a write to a reset peer must return EPIPE, not kill the
// process) and installs SIGTERM/SIGINT handlers that ask the event loop to
// exit cleanly. Called once from main().
void install_signal_handlers();

// True once SIGTERM or SIGINT was received.
bool shutdown_requested();

// Set once in main.cpp immediately after the real Server is constructed, so
// command handlers (cmd_save/cmd_bgsave) can reach it without threading a
// Server& through execute_command() and every handler signature -- matches
// the same raw-global pattern used for the four datastore instances in
// command_dispatch.h.
extern Server *g_server;
