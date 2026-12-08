#pragma once

#include "resp_parser.h"

#include <sys/types.h>
#include <unordered_map>

// Server: owns the epoll event loop, the listening socket, one timerfd for
// periodic tasks (active expiry now as a no-op hook; replication heartbeats
// later), and the set of currently-connected clients.
//
// Single-threaded, single event loop -- consistent with the already-decided
// concurrency model (see g_string_store comment in command_dispatch.cpp).
class Server
{
public:
    explicit Server(int port);
    ~Server();

    // Real entry point. Blocks forever processing events. Returns non-zero
    // only on a fatal setup error (bind/listen/epoll_create failure).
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

    // Records the pid of a just-forked BGSAVE child so handle_timer_tick()
    // can poll for its completion via non-blocking waitpid(). Set by
    // cmd_bgsave in the parent, immediately after fork().
    void set_bgsave_child_pid(pid_t pid) { bgsave_child_pid_ = pid; }

private:
    bool setup_listen_socket();
    bool setup_timer();
    void event_loop(long max_ticks); // max_ticks < 0 means run forever
    void accept_new_connection();
    void handle_client_readable(int fd);
    void handle_timer_tick();
    void active_expire_cycle(); // no-op for now, see handover doc
    void close_client(int fd);

    int port_;
    int listen_fd_ = -1;
    int timer_fd_ = -1;
    int epoll_fd_ = -1;
    long timer_tick_count_ = 0;
    pid_t bgsave_child_pid_ = -1;

    std::unordered_map<int, ClientConnection> clients_;
};

// Set once in main.cpp immediately after the real Server is constructed, so
// command handlers (cmd_save/cmd_bgsave) can reach it without threading a
// Server& through execute_command() and every handler signature -- matches
// the same raw-global pattern used for the four datastore instances in
// command_dispatch.h.
extern Server *g_server;