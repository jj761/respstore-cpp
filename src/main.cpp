#include "server.h"
#include "aof.h"
#include "rdb.h"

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
                     "usage: %s [port] [--port N] [--dir PATH]\n"
                     "  --port N    TCP port to listen on (default 6380)\n"
                     "  --dir PATH  data directory for respstore.aof / respstore.rdb\n"
                     "              (default: the current directory)\n",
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
        if (arg == "--port" || arg == "--dir")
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
            else
            {
                dir = value;
            }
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
    aof_init();

    Server server(port);
    g_server = &server;

    rdb_load();
    aof_replay();

    return server.run();
}
