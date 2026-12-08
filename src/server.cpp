#include "server.h"
#include "command_dispatch.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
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
    addr.sin_addr.s_addr = INADDR_ANY;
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
    if (listen(listen_fd_, 16) < 0)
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
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, 0);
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

int Server::run()
{
    if (!setup_listen_socket() || !setup_timer())
    {
        return 1;
    }

    epoll_fd_ = epoll_create1(0);
    if (epoll_fd_ < 0)
    {
        std::perror("epoll_create1");
        return 1;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev) < 0)
    {
        std::perror("epoll_ctl listen_fd");
        return 1;
    }

    ev.events = EPOLLIN;
    ev.data.fd = timer_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &ev) < 0)
    {
        std::perror("epoll_ctl timer_fd");
        return 1;
    }

    std::printf("respstore listening on port %d (Phase 3 event loop)\n", port_);
    event_loop(-1);
    return 0;
}

void Server::run_for_testing(long tick_target)
{
    if (!setup_listen_socket() || !setup_timer())
    {
        std::fprintf(stderr, "run_for_testing: setup failed\n");
        return;
    }

    epoll_fd_ = epoll_create1(0);
    if (epoll_fd_ < 0)
    {
        std::perror("epoll_create1");
        return;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev);

    ev.events = EPOLLIN;
    ev.data.fd = timer_fd_;
    epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &ev);

    event_loop(tick_target);
}

void Server::event_loop(long max_ticks)
{
    epoll_event events[kMaxEpollEvents];

    while (max_ticks < 0 || timer_tick_count_ < max_ticks)
    {
        int n = epoll_wait(epoll_fd_, events, kMaxEpollEvents, -1);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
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
                handle_client_readable(fd);
            }
        }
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
            std::perror("accept");
            return;
        }

        if (!set_nonblocking(client_fd))
        {
            std::perror("fcntl client_fd nonblock");
            close(client_fd);
            continue;
        }

        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));
        std::printf("accepted connection from %s:%d\n", ip_str, ntohs(client_addr.sin_port));

        ClientConnection conn;
        conn.fd = client_fd;
        clients_[client_fd] = conn;

        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = client_fd;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, client_fd, &ev) < 0)
        {
            std::perror("epoll_ctl client_fd");
            close_client(client_fd);
        }
    }
}

void Server::handle_client_readable(int fd)
{
    auto it = clients_.find(fd);
    if (it == clients_.end())
        return; // stale event, already closed
    ClientConnection &conn = it->second;

    char recv_buf[4096];
    while (true)
    {
        ssize_t n = recv(fd, recv_buf, sizeof(recv_buf), 0);
        if (n > 0)
        {
            conn.read_buffer.append(recv_buf, static_cast<size_t>(n));
            continue; // drain until EAGAIN or 0
        }
        if (n == 0)
        {
            std::printf("client disconnected (fd=%d)\n", fd);
            close_client(fd);
            return;
        }
        // n < 0
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break; // drained
        std::perror("recv");
        close_client(fd);
        return;
    }

    while (true)
    {
        ParseOutcome outcome = try_parse_one_command(conn);
        if (outcome.result == ParseResult::Incomplete)
            break;
        if (outcome.result == ParseResult::ProtocolError)
        {
            std::printf("protocol error (fd=%d): %s\n", fd, outcome.error_message.c_str());
            close_client(fd);
            return;
        }

        execute_command(conn, outcome.command);

        if (!conn.write_buffer.empty())
        {
            // Blocking send -- backpressure/partial-write handling is
            // explicitly out of scope for this pass; flagged as a known
            // gap, not silently correct. Revisit if a slow-client test
            // (Phase 6 plan) exposes it.
            ssize_t sent = send(fd, conn.write_buffer.data(), conn.write_buffer.size(), 0);
            if (sent < 0)
            {
                std::perror("send");
                close_client(fd);
                return;
            }
            conn.write_buffer.clear();
        }
    }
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

    // New (Phase 5, RDB): poll for a still-running BGSAVE child's
    // completion. Non-blocking (WNOHANG) -- this runs on every timer tick
    // (every 100ms), so it must never block the event loop waiting on the
    // child. bgsave_child_pid_ == -1 means no BGSAVE is in flight, the
    // common case, so this is a cheap no-op check most ticks.
    if (bgsave_child_pid_ > 0)
    {
        int status = 0;
        pid_t result = waitpid(bgsave_child_pid_, &status, WNOHANG);
        if (result == bgsave_child_pid_)
        {
            bgsave_child_pid_ = -1;
        }
    }
}

void Server::active_expire_cycle()
{
    // Intentional no-op -- see handover doc. Lazy expiry (find_valid) is
    // the only expiry mechanism implemented as of Phase 3. Wire in a real
    // sweep here if/when that becomes necessary.
}

void Server::close_client(int fd)
{
    epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);
    clients_.erase(fd);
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