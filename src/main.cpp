#include "server.h"

#include <cstdio>
#include <cstdlib>

int main(int argc, char **argv)
{
    int port = 6380;
    if (argc > 1)
    {
        port = std::atoi(argv[1]);
        if (port <= 0)
        {
            std::fprintf(stderr, "invalid port: %s\n", argv[1]);
            return 1;
        }
    }

    Server server(port);
    return server.run();
}