#include "replication.h"

#include "command_dispatch.h"
#include "persistence.h"
#include "rdb.h"
#include "resp_parser.h"
#include "server.h"

#include <arpa/inet.h>
#include <cctype>
#include <cstdlib>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <random>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
    enum class Role
    {
        Leader,
        Follower
    };

    enum class LinkState
    {
        Disconnected,
        Connecting,       // non-blocking connect() in progress
        WaitPong,         // sent PING
        WaitReplconf,     // sent REPLCONF listening-port
        WaitPsync,        // sent PSYNC ? -1
        WaitPayloadHeader, // got +FULLRESYNC, waiting for $<len>
        ReceivingPayload, // reading <len> snapshot bytes
        Connected         // streaming
    };

    struct ReplicaInfo
    {
        int fd = -1;
        std::string ip;
        int listening_port = 0;
        long long ack_offset = 0;
        long long last_ack_ms = 0;
        bool acked = false;
    };

    struct State
    {
        Role role = Role::Leader;
        std::string replid;
        long long master_offset = 0; // leader: bytes propagated

        // Leader side.
        std::vector<ReplicaInfo> replicas;
        std::vector<std::pair<int, int>> pending_ports; // fd -> REPLCONF listening-port

        // Follower side.
        std::string master_host;
        int master_port = 0;
        LinkState link = LinkState::Disconnected;
        int link_fd = -1;
        long long last_attempt_ms = 0;
        long long last_io_ms = 0;
        size_t payload_len = 0;
        std::string master_replid;
        long long processed_offset = -1; // -1 until the first full sync
        long long tick = 0;
    };

    State g;

    constexpr long long kLinkTimeoutMs = 60'000;
    constexpr long long kReconnectIntervalMs = 1'000;

    long long now_ms()
    {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    std::string new_replid()
    {
        static const char hex[] = "0123456789abcdef";
        std::random_device rd;
        std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^ rd());
        std::string id(40, '0');
        for (auto &c : id)
            c = hex[rng() & 15];
        return id;
    }

    ReplicaInfo *find_replica(int fd)
    {
        for (auto &r : g.replicas)
            if (r.fd == fd)
                return &r;
        return nullptr;
    }

    // Drops the current master link (if any) without touching the data.
    void drop_link()
    {
        if (g.link_fd >= 0 && g_server != nullptr)
        {
            if (ClientConnection *c = g_server->find_client(g.link_fd))
                c->is_master_link = false; // a closing link must not be read as the new one
            g_server->close_later(g.link_fd);
        }
        g.link_fd = -1;
        g.link = LinkState::Disconnected;
    }

    void drop_all_replicas()
    {
        for (auto &r : g.replicas)
            if (g_server != nullptr)
                g_server->close_later(r.fd);
        g.replicas.clear();
    }

    void send_ack(ClientConnection &conn)
    {
        long long off = g.processed_offset < 0 ? 0 : g.processed_offset;
        conn.write_buffer += encode_resp_array({"REPLCONF", "ACK", std::to_string(off)});
        if (g_server != nullptr)
            g_server->mark_dirty(conn.fd);
    }

    void start_connect()
    {
        g.last_attempt_ms = now_ms();
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *res = nullptr;
        std::string port = std::to_string(g.master_port);
        int rc = getaddrinfo(g.master_host.c_str(), port.c_str(), &hints, &res);
        if (rc != 0 || res == nullptr)
        {
            std::fprintf(stderr, "replication: cannot resolve %s: %s\n", g.master_host.c_str(), gai_strerror(rc));
            return;
        }
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (fd < 0)
        {
            freeaddrinfo(res);
            return;
        }
        rc = connect(fd, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);
        if (rc < 0 && errno != EINPROGRESS)
        {
            close(fd);
            return; // retried from the timer
        }
        if (!g_server->add_connection(fd, /*master_link=*/true))
        {
            close(fd);
            return;
        }
        g.link_fd = fd;
        g.link = LinkState::Connecting;
        g.last_io_ms = now_ms();
        std::printf("replication: connecting to master %s:%d\n", g.master_host.c_str(), g.master_port);
    }

    // Takes one CRLF-terminated line off the front of the read buffer.
    bool take_line(ClientConnection &conn, std::string &line)
    {
        size_t crlf = conn.read_buffer.find("\r\n");
        if (crlf == std::string::npos)
            return false;
        line = conn.read_buffer.substr(0, crlf);
        conn.read_buffer.erase(0, crlf + 2);
        return true;
    }

    void send_handshake_command(ClientConnection &conn, const std::vector<std::string> &argv)
    {
        conn.write_buffer += encode_resp_array(argv);
    }

    // The snapshot has fully arrived: replace the dataset with it.
    bool load_snapshot(const std::string &image)
    {
        std::string err;
        if (!rdb_check_image(image, err))
        {
            std::fprintf(stderr, "replication: rejected snapshot from master: %s\n", err.c_str());
            return false;
        }
        // A BGSAVE that started before the sync would describe the old
        // dataset and then delete AOF segments; stop it first.
        persistence_abort_bgsave();
        g_string_store.clear();
        g_hash_store.clear();
        g_list_store.clear();
        g_zset_store.clear();
        RdbLoadResult r = rdb_load_from_memory(image);
        if (!r.ok)
        {
            std::fprintf(stderr, "replication: snapshot from master failed to load: %s\n", r.error.c_str());
            return false;
        }
        // Make the follower's own disk state describe what it now holds: the
        // old AOF segments describe the dataset that was just replaced.
        if (!persistence_save(err))
            std::fprintf(stderr, "replication: could not persist the synced dataset: %s\n", err.c_str());
        std::printf("replication: full sync done, %llu keys loaded\n", static_cast<unsigned long long>(r.keys));
        return true;
    }

    const char *link_state_name(LinkState s)
    {
        switch (s)
        {
        case LinkState::Disconnected:
            return "connect";
        case LinkState::Connecting:
        case LinkState::WaitPong:
        case LinkState::WaitReplconf:
        case LinkState::WaitPsync:
            return "connecting";
        case LinkState::WaitPayloadHeader:
        case LinkState::ReceivingPayload:
            return "sync";
        case LinkState::Connected:
            return "connected";
        }
        return "connect";
    }
} // namespace

void replication_init()
{
    g.replid = new_replid();
}

void replication_set_master(const std::string &host, int port)
{
    drop_link();
    drop_all_replicas(); // no chained replication
    g.role = Role::Follower;
    g.master_host = host;
    g.master_port = port;
    g.last_attempt_ms = 0; // connect on the next tick
    std::printf("replication: now a replica of %s:%d\n", host.c_str(), port);
}

void replication_promote()
{
    if (g.role == Role::Leader)
        return;
    drop_link();
    g.role = Role::Leader;
    g.replid = new_replid(); // a new history starts here
    g.master_offset = g.processed_offset < 0 ? 0 : g.processed_offset;
    g.master_host.clear();
    g.master_port = 0;
    std::printf("replication: promoted to master\n");
}

bool replication_is_follower()
{
    return g.role == Role::Follower;
}

void replication_feed(const std::vector<std::string> &argv)
{
    if (g.replicas.empty() || g_server == nullptr)
        return;
    std::string encoded = encode_resp_array(argv);
    g.master_offset += static_cast<long long>(encoded.size());
    for (const auto &r : g.replicas)
    {
        if (ClientConnection *c = g_server->find_client(r.fd))
        {
            c->write_buffer += encoded;
            g_server->mark_dirty(r.fd);
        }
    }
}

void replication_handle_psync(ClientConnection &conn, const std::vector<std::string> &args)
{
    if (args.size() != 3)
    {
        conn.write_buffer += encode_error("ERR wrong number of arguments for 'psync' command");
        return;
    }
    if (g.role == Role::Follower)
    {
        conn.write_buffer += encode_error("ERR replicas of a replica are not supported");
        return;
    }
    if (conn.is_replica_connection)
        return;

    // Snapshot and registration in one step: see the ordering note in
    // replication.h.
    std::string image = rdb_serialize(0);
    conn.write_buffer += "+FULLRESYNC " + g.replid + " " + std::to_string(g.master_offset) + "\r\n";
    conn.write_buffer += "$" + std::to_string(image.size()) + "\r\n";
    conn.write_buffer += image;
    conn.is_replica_connection = true;
    conn.replica_allowance = image.size();

    ReplicaInfo info;
    info.fd = conn.fd;
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    char ip[INET_ADDRSTRLEN] = "?";
    if (getpeername(conn.fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
    info.ip = ip;
    for (auto it = g.pending_ports.begin(); it != g.pending_ports.end(); ++it)
        if (it->first == conn.fd)
        {
            info.listening_port = it->second;
            g.pending_ports.erase(it);
            break;
        }
    info.ack_offset = g.master_offset;
    info.last_ack_ms = now_ms();
    g.replicas.push_back(info);
    std::printf("replication: replica %s:%d attached, full sync of %zu bytes\n", info.ip.c_str(),
                info.listening_port, image.size());
}

void replication_handle_replconf(ClientConnection &conn, const std::vector<std::string> &args)
{
    if (args.size() < 3 || args.size() % 2 == 0)
    {
        conn.write_buffer += encode_error("ERR syntax error");
        return;
    }
    std::string opt = args[1];
    for (auto &c : opt)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (opt == "ack")
    {
        // Acks get no reply (the replica does not read one).
        if (ReplicaInfo *r = find_replica(conn.fd))
        {
            r->ack_offset = std::atoll(args[2].c_str());
            r->last_ack_ms = now_ms();
            r->acked = true;
        }
        return;
    }
    if (opt == "listening-port")
    {
        int port = std::atoi(args[2].c_str());
        bool found = false;
        for (auto &p : g.pending_ports)
            if (p.first == conn.fd)
            {
                p.second = port;
                found = true;
            }
        if (!found)
            g.pending_ports.push_back({conn.fd, port});
    }
    conn.write_buffer += encode_simple_string("OK"); // capa and others: accepted, ignored
}

void replication_on_close(int fd)
{
    for (auto it = g.replicas.begin(); it != g.replicas.end(); ++it)
        if (it->fd == fd)
        {
            std::printf("replication: replica %s:%d disconnected\n", it->ip.c_str(), it->listening_port);
            g.replicas.erase(it);
            break;
        }
    for (auto it = g.pending_ports.begin(); it != g.pending_ports.end(); ++it)
        if (it->first == fd)
        {
            g.pending_ports.erase(it);
            break;
        }
    if (fd == g.link_fd)
    {
        std::printf("replication: lost the link to master %s:%d\n", g.master_host.c_str(), g.master_port);
        g.link_fd = -1;
        g.link = LinkState::Disconnected;
    }
}

bool replication_replica_over_limit(const ClientConnection &conn)
{
    return conn.is_replica_connection && conn.pending_output() > conn.replica_allowance + kReplicaOutputLimit;
}

bool replication_link_in_handshake(const ClientConnection &conn)
{
    return conn.is_master_link && conn.fd == g.link_fd && g.link != LinkState::Connected;
}

bool replication_link_connecting(const ClientConnection &conn)
{
    return conn.is_master_link && conn.fd == g.link_fd && g.link == LinkState::Connecting;
}

bool replication_handshake_step(ClientConnection &conn, unsigned events)
{
    if (g.link == LinkState::Connecting)
    {
        if ((events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) == 0)
            return true;
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(conn.fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0)
        {
            std::fprintf(stderr, "replication: connect to %s:%d failed: %s\n", g.master_host.c_str(),
                         g.master_port, std::strerror(err));
            return false;
        }
        g.link = LinkState::WaitPong;
        g.last_io_ms = now_ms();
        send_handshake_command(conn, {"PING"});
        return true;
    }

    std::string line;
    while (true)
    {
        switch (g.link)
        {
        case LinkState::WaitPong:
            if (!take_line(conn, line))
                return !conn.peer_closed;
            if (line.empty() || line[0] != '+')
            {
                std::fprintf(stderr, "replication: master replied to PING with '%s'\n", line.c_str());
                return false;
            }
            send_handshake_command(conn, {"REPLCONF", "listening-port",
                                          std::to_string(g_server != nullptr ? g_server->port() : 0)});
            g.link = LinkState::WaitReplconf;
            break;

        case LinkState::WaitReplconf:
            if (!take_line(conn, line))
                return !conn.peer_closed;
            if (line != "+OK")
            {
                std::fprintf(stderr, "replication: master refused REPLCONF: '%s'\n", line.c_str());
                return false;
            }
            send_handshake_command(conn, {"PSYNC", "?", "-1"});
            g.link = LinkState::WaitPsync;
            break;

        case LinkState::WaitPsync:
        {
            if (!take_line(conn, line))
                return !conn.peer_closed;
            // +FULLRESYNC <replid> <offset>
            if (line.rfind("+FULLRESYNC ", 0) != 0)
            {
                std::fprintf(stderr, "replication: master refused PSYNC: '%s'\n", line.c_str());
                return false;
            }
            size_t sp = line.find(' ', 12);
            if (sp == std::string::npos)
                return false;
            g.master_replid = line.substr(12, sp - 12);
            g.processed_offset = std::atoll(line.c_str() + sp + 1);
            g.link = LinkState::WaitPayloadHeader;
            break;
        }

        case LinkState::WaitPayloadHeader:
            // A leader may send bare newlines as keepalives before the payload.
            while (!conn.read_buffer.empty() && conn.read_buffer[0] == '\n')
                conn.read_buffer.erase(0, 1);
            if (!take_line(conn, line))
                return !conn.peer_closed;
            if (line.size() < 2 || line[0] != '$')
            {
                std::fprintf(stderr, "replication: bad snapshot header '%s'\n", line.c_str());
                return false;
            }
            g.payload_len = static_cast<size_t>(std::strtoull(line.c_str() + 1, nullptr, 10));
            g.link = LinkState::ReceivingPayload;
            break;

        case LinkState::ReceivingPayload:
        {
            if (conn.read_buffer.size() < g.payload_len)
                return !conn.peer_closed;
            std::string image = conn.read_buffer.substr(0, g.payload_len);
            conn.read_buffer.erase(0, g.payload_len);
            if (!load_snapshot(image))
                return false;
            g.link = LinkState::Connected;
            send_ack(conn);
            return true; // remaining bytes are the command stream
        }

        default:
            return true;
        }
    }
}

void replication_note_applied(ClientConnection &conn, size_t bytes, bool was_ping)
{
    g.processed_offset += static_cast<long long>(bytes);
    g.last_io_ms = now_ms();
    if (was_ping)
        send_ack(conn);
}

void replication_cron()
{
    ++g.tick;
    long long now = now_ms();
    if (g.role == Role::Follower)
    {
        if (g.link == LinkState::Disconnected && g_server != nullptr && now - g.last_attempt_ms >= kReconnectIntervalMs)
            start_connect();
        else if (g.link != LinkState::Disconnected && g.link_fd >= 0)
        {
            ClientConnection *c = g_server != nullptr ? g_server->find_client(g.link_fd) : nullptr;
            if (c != nullptr && !c->read_buffer.empty())
                g.last_io_ms = now; // bytes are arriving (e.g. a large snapshot)
            if (now - g.last_io_ms > kLinkTimeoutMs)
            {
                std::fprintf(stderr, "replication: no data from master for %lld s, reconnecting\n",
                             kLinkTimeoutMs / 1000);
                drop_link();
            }
            else if (g.link == LinkState::Connected && c != nullptr && g.tick % 10 == 0)
                send_ack(*c);
        }
    }
    else if (!g.replicas.empty() && g.tick % 10 == 0)
    {
        replication_feed({"PING"}); // heartbeat; also advances the offset
    }
}

void replication_role_reply(ClientConnection &conn)
{
    std::string &out = conn.write_buffer;
    if (g.role == Role::Leader)
    {
        out += "*3\r\n";
        out += encode_bulk_string("master");
        out += encode_integer(g.master_offset);
        out += "*" + std::to_string(g.replicas.size()) + "\r\n";
        for (const auto &r : g.replicas)
            out += encode_resp_array({r.ip, std::to_string(r.listening_port), std::to_string(r.ack_offset)});
        return;
    }
    out += "*5\r\n";
    out += encode_bulk_string("slave");
    out += encode_bulk_string(g.master_host);
    out += encode_integer(g.master_port);
    out += encode_bulk_string(link_state_name(g.link));
    out += encode_integer(g.processed_offset);
}

std::string replication_info_section()
{
    std::string out = "# Replication\r\n";
    long long now = now_ms();
    if (g.role == Role::Leader)
    {
        out += "role:master\r\n";
        out += "connected_slaves:" + std::to_string(g.replicas.size()) + "\r\n";
        for (size_t i = 0; i < g.replicas.size(); ++i)
        {
            const ReplicaInfo &r = g.replicas[i];
            out += "slave" + std::to_string(i) + ":ip=" + r.ip + ",port=" + std::to_string(r.listening_port) +
                   ",state=" + (r.acked ? "online" : "send_bulk") + ",offset=" + std::to_string(r.ack_offset) +
                   ",lag=" + std::to_string((now - r.last_ack_ms) / 1000) + "\r\n";
        }
        out += "master_replid:" + g.replid + "\r\n";
        out += "master_repl_offset:" + std::to_string(g.master_offset) + "\r\n";
    }
    else
    {
        bool up = g.link == LinkState::Connected;
        bool syncing = g.link == LinkState::WaitPayloadHeader || g.link == LinkState::ReceivingPayload;
        out += "role:slave\r\n";
        out += "master_host:" + g.master_host + "\r\n";
        out += "master_port:" + std::to_string(g.master_port) + "\r\n";
        out += std::string("master_link_status:") + (up ? "up" : "down") + "\r\n";
        out += "master_last_io_seconds_ago:" + std::to_string(up ? (now - g.last_io_ms) / 1000 : -1) + "\r\n";
        out += std::string("master_sync_in_progress:") + (syncing ? "1" : "0") + "\r\n";
        out += "slave_repl_offset:" + std::to_string(g.processed_offset) + "\r\n";
        out += "slave_read_only:1\r\n";
        out += "connected_slaves:0\r\n";
        out += "master_replid:" + (g.master_replid.empty() ? g.replid : g.master_replid) + "\r\n";
        out += "master_repl_offset:" + std::to_string(g.processed_offset) + "\r\n";
    }
    out += "\r\n";
    return out;
}
