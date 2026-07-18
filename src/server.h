#pragma once

#include "resp_parser.h"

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

    std::unordered_map<int, ClientConnection> clients_;
};