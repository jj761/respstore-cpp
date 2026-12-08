// Smallest possible end-to-end test: start the real server binary in a temp
// directory, talk to it over a real TCP socket, kill it. Exists mainly to
// prove the ServerProcess/RespClient helpers in test_util.h are reliable
// before the larger integration and crash-recovery suites build on them.

#include "test_util.h"

using namespace test_util;

int main()
{
    TempDir dir;
    int port = find_free_port();
    ServerProcess server(dir.path(), port);

    check(server.start(), "server starts and accepts connections");

    RespClient client(port);
    check(client.connected(), "client connects");
    check(client.cmd({"PING"}).type == Reply::Type::Simple, "PING gets a simple-string reply");
    check(client.cmd({"SET", "k", "v"}).is_ok(), "SET replies OK over TCP");
    check(client.cmd({"GET", "k"}).is_bulk("v"), "GET returns the value over TCP");

    server.kill9();
    check(!server.alive(), "server is gone after SIGKILL");

    return test_summary();
}
