#include "server.h"
#include "aof.h"
#include "command_dispatch.h"
#include "persistence.h"
#include "replication.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

// Definition for the extern declared in server.h. Set once in main.cpp
// immediately after the real Server is constructed. nullptr until then --
// nothing dereferences it before that point (no command handler that uses
// it can run before the server starts accepting connections).
Server *g_server = nullptr;

namespace
{
    constexpr int kMaxEpollEvents = 64;
    constexpr long kTimerIntervalNs = 100'000'000L; // 100ms -> ~20 ticks in 2s

    // Written only by the signal handler, read by the event loop.
    volatile sig_atomic_t g_shutdown_flag = 0;

    void on_shutdown_signal(int)
    {
        g_shutdown_flag = 1;
    }

    bool set_nonblocking(int fd)
    {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0)
        {
            return false;
        }
        return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    }
} // namespace

void install_signal_handlers()
{
    struct sigaction ign{};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigaction(SIGPIPE, &ign, nullptr);

    // No SA_RESTART: epoll_wait must return EINTR so the loop notices the
    // flag right away. Even if the signal lands just before epoll_wait
    // blocks, the 100ms timer wakes the loop, so shutdown is never delayed
    // by more than one tick.
    struct sigaction term{};
    term.sa_handler = on_shutdown_signal;
    sigemptyset(&term.sa_mask);
    term.sa_flags = 0;
    sigaction(SIGTERM, &term, nullptr);
    sigaction(SIGINT, &term, nullptr);
}

bool shutdown_requested()
{
    return g_shutdown_flag != 0;
}

Server::Server(int port) : port_(port) {}

Server::~Server()
{
    if (listen_fd_ >= 0)
        close(listen_fd_);
    if (timer_fd_ >= 0)
        close(timer_fd_);
    if (epoll_fd_ >= 0)
        close(epoll_fd_);
    for (auto &kv : clients_)
    {
        close(kv.first);
    }
}

bool Server::setup_listen_socket()
{
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0)
    {
        std::perror("socket");
        return false;
    }

    int reuse = 1;
    if (setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
    {
        std::perror("setsockopt");
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (inet_pton(AF_INET, bind_address_.c_str(), &addr.sin_addr) != 1)
    {
        std::fprintf(stderr, "invalid --bind address: %s\n", bind_address_.c_str());
        return false;
    }
    addr.sin_port = htons(static_cast<uint16_t>(port_));

    if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
    {
        std::perror("bind");
        return false;
    }
    if (port_ == 0)
    {
        // Port 0 asks the kernel for a free ephemeral port; read back which
        // one it picked so port() reports something a client can use.
        socklen_t len = sizeof(addr);
        if (getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
        {
            port_ = ntohs(addr.sin_port);
        }
    }
    if (listen(listen_fd_, 511) < 0)
    {
        std::perror("listen");
        return false;
    }
    if (!set_nonblocking(listen_fd_))
    {
        std::perror("fcntl listen_fd nonblock");
        return false;
    }
    return true;
}

bool Server::setup_timer()
{
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (timer_fd_ < 0)
    {
        std::perror("timerfd_create");
        return false;
    }

    itimerspec spec{};
    spec.it_value.tv_sec = 0;
    spec.it_value.tv_nsec = kTimerIntervalNs;
    spec.it_interval.tv_sec = 0;
    spec.it_interval.tv_nsec = kTimerIntervalNs;

    if (timerfd_settime(timer_fd_, 0, &spec, nullptr) < 0)
    {
        std::perror("timerfd_settime");
        return false;
    }
    return true;
}

bool Server::setup()
{
    if (!setup_listen_socket() || !setup_timer())
    {
        return false;
    }

    epoll_fd_ = epoll_create1(0);
    if (epoll_fd_ < 0)
    {
        std::perror("epoll_create1");
        return false;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev) < 0)
    {
        std::perror("epoll_ctl listen_fd");
        return false;
    }

    ev.events = EPOLLIN;
    ev.data.fd = timer_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &ev) < 0)
    {
        std::perror("epoll_ctl timer_fd");
        return false;
    }
    return true;
}

int Server::run()
{
    if (!setup())
    {
        return 1;
    }
    std::printf("respstore %s listening on port %d\n", RESPSTORE_VERSION, port_);
    std::fflush(stdout);
    event_loop(-1);
    std::printf("respstore shutting down (signal received)\n");
    std::fflush(stdout);
    return 0;
}

void Server::run_for_testing(long tick_target)
{
    if (!setup())
    {
        std::fprintf(stderr, "run_for_testing: setup failed\n");
        return;
    }
    event_loop(tick_target);
}

void Server::event_loop(long max_ticks)
{
    epoll_event events[kMaxEpollEvents];

    while ((max_ticks < 0 || timer_tick_count_ < max_ticks) && !shutdown_requested())
    {
        int n = epoll_wait(epoll_fd_, events, kMaxEpollEvents, -1);
        if (n < 0)
        {
            if (errno == EINTR)
                continue; // re-checks the shutdown flag
            std::perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; ++i)
        {
            int fd = events[i].data.fd;
            if (fd == listen_fd_)
            {
                accept_new_connection();
            }
            else if (fd == timer_fd_)
            {
                handle_timer_tick();
            }
            else
            {
                handle_client_event(fd, events[i].events);
            }
        }
        after_events();
    }
}

void Server::accept_new_connection()
{
    while (true)
    {
        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd_, reinterpret_cast<sockaddr *>(&client_addr), &client_len);
        if (client_fd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return; // drained
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            std::perror("accept");
            return;
        }

        if (!set_nonblocking(client_fd))
        {
            std::perror("fcntl client_fd nonblock");
            close(client_fd);
            continue;
        }
        ++total_connections_;
        if (clients_.size() >= max_clients_)
        {
            // Same behavior as Redis: tell the client why, then close.
            static const char kFull[] = "-ERR max number of clients reached\r\n";
            send(client_fd, kFull, sizeof(kFull) - 1, MSG_NOSIGNAL);
            close(client_fd);
            ++rejected_connections_;
            continue;
        }
        // Replies are written in one burst per event-loop pass, so Nagle's
        // algorithm only adds latency (it would hold back a small reply
        // waiting for the ACK of the previous one).
        int one = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        ClientConnection conn;
        conn.fd = client_fd;
        conn.epoll_events = EPOLLIN | EPOLLRDHUP;

        epoll_event ev{};
        ev.events = conn.epoll_events;
        ev.data.fd = client_fd;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, client_fd, &ev) < 0)
        {
            std::perror("epoll_ctl client_fd");
            close(client_fd);
            continue;
        }
        clients_[client_fd] = std::move(conn);
    }
}

// One epoll event for a client socket. Order matters: drain pending output
// first (EPOLLOUT), then read new input, then let service_client() run
// commands, flush, and pick the next interest mask.
void Server::handle_client_event(int fd, uint32_t events)
{
    auto it = clients_.find(fd);
    if (it == clients_.end())
        return; // stale event for a client closed earlier in this batch
    ClientConnection &conn = it->second;
    if (conn.pending_close)
        return;

    if (replication_link_in_handshake(conn))
    {
        // Follower side, before the snapshot is loaded: the bytes from the
        // master are handshake replies and snapshot data, not commands.
        if (!replication_link_connecting(conn) && (events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)))
        {
            if (!read_input(conn))
                return;
        }
        if (!replication_handshake_step(conn, events))
        {
            close_client(fd);
            return;
        }
        if (replication_link_connecting(conn))
            return; // still waiting for connect(); keep EPOLLOUT registered
        if (replication_link_in_handshake(conn))
        {
            if (flush_output(conn))
                update_interest(conn);
            return;
        }
        // Snapshot loaded: whatever followed it is the command stream.
    }
    else if (events & EPOLLERR)
    {
        close_client(fd);
        return;
    }
    else if (events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP))
    {
        if (!read_input(conn))
            return;
    }
    service_client(conn);
}

bool Server::read_input(ClientConnection &conn)
{
    // While paused by backpressure, leave bytes in the kernel buffer: that
    // pushes back on the client through TCP flow control.
    if (conn.peer_closed || conn.pending_output() >= kOutputSoftLimit)
        return true;

    char recv_buf[65536];
    size_t total = 0;
    while (total < kMaxReadPerEvent)
    {
        ssize_t n = recv(conn.fd, recv_buf, sizeof(recv_buf), 0);
        if (n > 0)
        {
            conn.read_buffer.append(recv_buf, static_cast<size_t>(n));
            total += static_cast<size_t>(n);
            if (conn.read_buffer.size() > kMaxQueryBuffer)
            {
                std::fprintf(stderr, "closing client fd=%d: query buffer exceeded %zu bytes\n", conn.fd,
                             kMaxQueryBuffer);
                close_client(conn.fd);
                return false;
            }
            continue;
        }
        if (n == 0)
        {
            // Peer finished sending. Commands already received still get
            // executed and answered; service_client closes once done.
            conn.peer_closed = true;
            return true;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return true;
        close_client(conn.fd); // ECONNRESET and friends
        return false;
    }
    return true;
}

bool Server::process_commands(ClientConnection &conn)
{
    while (!conn.close_after_flush)
    {
        if (conn.pending_output() >= kOutputSoftLimit)
            return true; // backpressure: resume once output drains

        size_t input_before = conn.unparsed_input();
        ParseOutcome outcome = try_parse_one_command(conn);
        if (outcome.result == ParseResult::Incomplete)
            return false;
        if (outcome.result == ParseResult::ProtocolError)
        {
            // Same behavior as Redis: report the error, then close. There is
            // no reliable way to resynchronize after a bad length field.
            conn.write_buffer += encode_error("ERR Protocol error: " + outcome.error_message);
            conn.close_after_flush = true;
            conn.read_buffer.clear();
            conn.parse_cursor = 0;
            return false;
        }
        if (conn.is_master_link)
        {
            // Commands from our master: execute, discard the reply, and
            // count the bytes for the replication offset.
            size_t reply_mark = conn.write_buffer.size();
            execute_command(conn, outcome.command);
            conn.write_buffer.resize(reply_mark);
            bool was_ping = outcome.command.size() == 1 && (outcome.command[0] == "PING" || outcome.command[0] == "ping");
            replication_note_applied(conn, input_before - conn.unparsed_input(), was_ping);
            continue;
        }
        execute_command(conn, outcome.command);
    }
    return false;
}

bool Server::flush_output(ClientConnection &conn)
{
    // Records of the writes being answered reach the AOF before any reply
    // does, so a process crash cannot lose an acknowledged write.
    aof_write_pending();
    while (conn.write_offset < conn.write_buffer.size())
    {
        ssize_t n = send(conn.fd, conn.write_buffer.data() + conn.write_offset,
                         conn.write_buffer.size() - conn.write_offset, MSG_NOSIGNAL);
        if (n > 0)
        {
            conn.write_offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break; // kernel buffer full; EPOLLOUT will tell us when to retry
        close_client(conn.fd); // EPIPE / ECONNRESET: peer is gone
        return false;
    }

    if (conn.write_offset == conn.write_buffer.size())
    {
        conn.write_buffer.clear();
        conn.write_offset = 0;
    }
    else if (conn.write_offset > (1u << 20) && conn.write_offset * 2 > conn.write_buffer.size())
    {
        // Compact once more than half the buffer is already sent, so the
        // memmove cost is amortized against the bytes it frees.
        conn.write_buffer.erase(0, conn.write_offset);
        conn.write_offset = 0;
    }
    return true;
}

bool Server::service_client(ClientConnection &conn)
{
    while (true)
    {
        bool stopped_by_backpressure = process_commands(conn);

        if (conn.pending_output() > kOutputHardLimit)
        {
            std::fprintf(stderr, "closing client fd=%d: output buffer exceeded %zu bytes\n",
                         conn.fd, kOutputHardLimit);
            close_client(conn.fd);
            return false;
        }
        // Group commit: replies to writes wait until after_events() has
        // made those writes durable with one fsync for the whole pass.
        if (aof_sync_pending())
        {
            mark_dirty(conn.fd);
            return true;
        }
        if (!flush_output(conn))
            return false;
        // If the flush made room, keep going with commands still buffered.
        if (!stopped_by_backpressure || conn.pending_output() >= kOutputSoftLimit)
            break;
    }

    if (conn.pending_output() == 0 && (conn.close_after_flush || conn.peer_closed))
    {
        // Nothing left to send and nothing more can arrive (any remaining
        // read_buffer bytes are an incomplete command the peer abandoned).
        close_client(conn.fd);
        return false;
    }
    update_interest(conn);
    return true;
}

void Server::update_interest(ClientConnection &conn)
{
    uint32_t want = 0;
    if (!conn.peer_closed && !conn.close_after_flush && conn.pending_output() < kOutputSoftLimit)
        want |= EPOLLIN | EPOLLRDHUP;
    if (conn.pending_output() > 0)
        want |= EPOLLOUT;
    if (want == conn.epoll_events)
        return;

    epoll_event ev{};
    ev.events = want;
    ev.data.fd = conn.fd;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, conn.fd, &ev) == 0)
        conn.epoll_events = want;
}

void Server::handle_timer_tick()
{
    uint64_t expirations = 0;
    ssize_t n = read(timer_fd_, &expirations, sizeof(expirations));
    if (n != sizeof(expirations))
    {
        // EAGAIN (spurious wakeup) or real error -- either way, not a tick.
        return;
    }
    timer_tick_count_ += static_cast<long>(expirations);
    active_expire_cycle();

    // Reap a finished BGSAVE child (non-blocking) and apply its result.
    persistence_poll_child();

    // appendfsync everysec: once per second (every 10 ticks of 100ms).
    if (timer_tick_count_ % 10 == 0)
        aof_periodic_fsync();

    // Reconnects, heartbeats and acks.
    replication_cron();
}

// Active expiry. Lazy expiry alone never frees a key that nobody reads
// again, so on every tick each store sweeps a bounded slice of its table
// (expire_some resumes where the previous call stopped). Like Redis, keep
// going while more than a quarter of what was examined had expired (there
// is probably more to reclaim), but never for longer than the time budget,
// so the sweep cannot stall the event loop.
void Server::active_expire_cycle()
{
    auto start = std::chrono::steady_clock::now();
    while (true)
    {
        size_t examined = 0, erased = 0, ex = 0;
        erased += g_string_store.expire_some(kExpireSampleBudget, ex);
        examined += ex;
        erased += g_hash_store.expire_some(kExpireSampleBudget, ex);
        examined += ex;
        erased += g_list_store.expire_some(kExpireSampleBudget, ex);
        examined += ex;
        erased += g_zset_store.expire_some(kExpireSampleBudget, ex);
        examined += ex;
        if (examined == 0 || erased * 4 <= examined)
            break;
        auto spent = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        if (spent.count() >= kExpireTimeBudgetUs)
            break;
    }
}

void Server::close_client(int fd)
{
    replication_on_close(fd);
    epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    clients_.erase(fd);
}

ClientConnection *Server::find_client(int fd)
{
    auto it = clients_.find(fd);
    return it == clients_.end() ? nullptr : &it->second;
}

void Server::mark_dirty(int fd)
{
    dirty_.push_back(fd);
}

void Server::close_later(int fd)
{
    if (ClientConnection *c = find_client(fd))
    {
        c->pending_close = true;
        to_close_.push_back(fd);
    }
}

bool Server::add_connection(int fd, bool master_link)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ClientConnection conn;
    conn.fd = fd;
    conn.is_master_link = master_link;
    conn.allow_inline = !master_link;
    // EPOLLOUT reports completion of the non-blocking connect().
    conn.epoll_events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
    epoll_event ev{};
    ev.events = conn.epoll_events;
    ev.data.fd = fd;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0)
        return false;
    clients_[fd] = std::move(conn);
    return true;
}

void Server::after_events()
{
    // Writes that sent no reply this pass (commands from our master, or
    // replies held back by backpressure) still reach the AOF every pass.
    aof_write_pending();

    for (int fd : to_close_)
        if (find_client(fd) != nullptr)
            close_client(fd);
    to_close_.clear();

    // Connections with output to send: replicas fed by replication_feed,
    // and clients whose replies were held back for the fsync. One fsync
    // first, then every reply of the pass goes out. Servicing a held-back
    // client may run more of its buffered commands; their writes are owed a
    // fsync again, so loop until a pass leaves nothing behind.
    while (!dirty_.empty())
    {
        aof_sync_owed();
        std::vector<int> batch;
        batch.swap(dirty_);
        for (int fd : batch)
        {
            ClientConnection *c = find_client(fd);
            if (c == nullptr || c->pending_close)
                continue;
            if (replication_replica_over_limit(*c))
            {
                std::fprintf(stderr, "dropping replica fd=%d: output buffer over the replica limit\n", fd);
                close_client(fd);
                continue;
            }
            if (replication_link_in_handshake(*c))
            {
                if (flush_output(*c))
                    update_interest(*c);
                continue;
            }
            service_client(*c);
        }
    }

    for (int fd : to_close_)
        if (find_client(fd) != nullptr)
            close_client(fd);
    to_close_.clear();
}

void Server::close_fds_for_fork_child()
{
    // Called immediately after fork(), in the BGSAVE child only. The child
    // inherited all of these fds (fork() duplicates the parent's fd table)
    // but does no networking of its own -- it just writes the RDB file and
    // exits. Holding these open would be at best a leak until child exit,
    // at worst actively wrong if the child's own file writes ever
    // coincided with fd-number reuse for something it shouldn't touch.
    if (epoll_fd_ >= 0)
    {
        close(epoll_fd_);
    }
    if (timer_fd_ >= 0)
    {
        close(timer_fd_);
    }
    if (listen_fd_ >= 0)
    {
        close(listen_fd_);
    }
    for (auto &kv : clients_)
    {
        close(kv.first);
    }
}
