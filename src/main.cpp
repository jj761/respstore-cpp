#include "server.h"
#include "aof.h"
#include "persistence.h"
#include "replication.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace
{
    void print_usage(const char *prog)
    {
        std::fprintf(stderr,
                     "usage: %s [port] [options]\n"
                     "  --port N                     TCP port to listen on (default 6380)\n"
                     "  --dir PATH                   data directory for the AOF segments and the\n"
                     "                               snapshot (default: the current directory)\n"
                     "  --appendfsync always|everysec|no   AOF fsync policy (default always)\n"
                     "  --aof-load-truncated yes|no  discard a torn final AOF record at startup\n"
                     "                               instead of refusing to start (default yes)\n"
                     "  --replicaof HOST PORT        start as a read-only replica of HOST:PORT\n"
                     "  --bind ADDR                  IPv4 address to listen on (default 127.0.0.1;\n"
                     "                               0.0.0.0 for every interface)\n"
                     "  --maxclients N               refuse connections beyond N (default 10000)\n",
                     prog);
    }

    bool parse_port(const char *s, int &out)
    {
        char *end = nullptr;
        long v = std::strtol(s, &end, 10);
        if (end == s || *end != '\0' || v <= 0 || v > 65535)
            return false;
        out = static_cast<int>(v);
        return true;
    }
} // namespace

int main(int argc, char **argv)
{
    // stdout usually goes to a log file; line buffering keeps the log
    // readable while the server runs instead of only at exit.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    int port = 6380;
    std::string dir;
    std::string master_host;
    int master_port = 0;
    std::string bind_address = "127.0.0.1";
    long max_clients = 10000;

    // Tiny hand-written parser: a bare first argument is still accepted as
    // the port (the original interface), plus --flag value pairs.
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help")
        {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--port" || arg == "--dir" || arg == "--appendfsync" || arg == "--aof-load-truncated")
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "missing value for %s\n", arg.c_str());
                return 1;
            }
            const char *value = argv[++i];
            if (arg == "--port")
            {
                if (!parse_port(value, port))
                {
                    std::fprintf(stderr, "invalid port: %s\n", value);
                    return 1;
                }
            }
            else if (arg == "--dir")
            {
                dir = value;
            }
            else if (arg == "--appendfsync")
            {
                std::string v = value;
                if (v == "always")
                    aof_set_fsync_policy(AofFsyncPolicy::Always);
                else if (v == "everysec")
                    aof_set_fsync_policy(AofFsyncPolicy::EverySec);
                else if (v == "no")
                    aof_set_fsync_policy(AofFsyncPolicy::No);
                else
                {
                    std::fprintf(stderr, "invalid --appendfsync value: %s\n", value);
                    return 1;
                }
            }
            else
            {
                std::string v = value;
                if (v != "yes" && v != "no")
                {
                    std::fprintf(stderr, "invalid --aof-load-truncated value: %s\n", value);
                    return 1;
                }
                aof_set_load_truncated(v == "yes");
            }
            continue;
        }
        if (arg == "--bind" || arg == "--maxclients")
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "missing value for %s\n", arg.c_str());
                return 1;
            }
            const char *value = argv[++i];
            if (arg == "--bind")
                bind_address = value;
            else
            {
                char *end = nullptr;
                max_clients = std::strtol(value, &end, 10);
                if (end == value || *end != '\0' || max_clients <= 0)
                {
                    std::fprintf(stderr, "invalid --maxclients value: %s\n", value);
                    return 1;
                }
            }
            continue;
        }
        if (arg == "--replicaof")
        {
            if (i + 2 >= argc || !parse_port(argv[i + 2], master_port))
            {
                std::fprintf(stderr, "usage: --replicaof HOST PORT\n");
                return 1;
            }
            master_host = argv[i + 1];
            i += 2;
            continue;
        }
        if (i == 1 && arg[0] != '-')
        {
            if (!parse_port(argv[i], port))
            {
                std::fprintf(stderr, "invalid port: %s\n", argv[i]);
                return 1;
            }
            continue;
        }
        std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
        print_usage(argv[0]);
        return 1;
    }

    // Like Redis's "dir" setting: change into the data directory once at
    // startup, so every persistence file path stays relative and the fork
    // for BGSAVE inherits the same directory.
    if (!dir.empty() && chdir(dir.c_str()) != 0)
    {
        std::fprintf(stderr, "FATAL: cannot change into data directory '%s': %s\n",
                     dir.c_str(), std::strerror(errno));
        return 1;
    }

    install_signal_handlers();

    Server server(port);
    server.set_bind_address(bind_address);
    server.set_max_clients(static_cast<size_t>(max_clients));
    g_server = &server;

    std::string err;
    if (!persistence_startup(err))
    {
        std::fprintf(stderr, "FATAL: %s\n", err.c_str());
        return 1;
    }

    // A replica first loads its own data (so it can serve reads right away),
    // then the timer connects it to its master for a full sync.
    replication_init();
    if (!master_host.empty())
        replication_set_master(master_host, master_port);

    int rc = server.run();
    persistence_shutdown();
    return rc;
}
