#pragma once

// ---------------------------------------------------------------------------
// test_util.h -- the one shared test helper for every test binary.
//
// Deliberately header-only and framework-free (project rule: tests are plain
// executables that print [PASS]/[FAIL] lines and return a non-zero exit code
// on any failure, registered with add_test in CMakeLists.txt). Everything a
// test needs lives here:
//
//   check() / test_summary()  -- the [PASS]/[FAIL] counter that each test
//                                file used to define its own copy of.
//   TempDir                   -- mkdtemp() directory, removed recursively on
//                                destruction, used as a server's data dir.
//   find_free_port()          -- bind to port 0, read the port back, close.
//   RespClient                -- blocking RESP2 client with a read timeout,
//                                used by the socket-level integration tests.
//   ServerProcess             -- fork+exec of the real respstore binary in a
//                                temp dir, with SIGKILL (crash) and SIGTERM
//                                (graceful) shutdown, for integration and
//                                crash-recovery tests.
//
// The integration helpers only need the path to the server binary, which
// CMake passes in as the RESPSTORE_BINARY compile definition.
// ---------------------------------------------------------------------------

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <ftw.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace test_util
{
    // --- check() and the summary -------------------------------------------

    inline int &passed_count()
    {
        static int n = 0;
        return n;
    }

    inline int &total_count()
    {
        static int n = 0;
        return n;
    }
} // namespace test_util

inline void check(bool condition, const std::string &test_name)
{
    ++test_util::total_count();
    if (condition)
    {
        ++test_util::passed_count();
        std::printf("[PASS] %s\n", test_name.c_str());
    }
    else
    {
        std::printf("[FAIL] %s\n", test_name.c_str());
    }
    std::fflush(stdout);
}

// Prints "N/M checks passed" and returns the process exit code: 0 only if
// every check passed AND at least one check ran (a test binary that silently
// ran nothing is a broken test, not a passing one).
inline int test_summary()
{
    int passed = test_util::passed_count();
    int total = test_util::total_count();
    std::printf("\n%d/%d checks passed\n", passed, total);
    return (total > 0 && passed == total) ? 0 : 1;
}

namespace test_util
{
    // --- Small file helpers -------------------------------------------------

    inline std::string read_file(const std::string &path)
    {
        std::ifstream in(path, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    inline void write_file(const std::string &path, const std::string &data, bool append = false)
    {
        std::ofstream out(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }

    inline bool file_exists(const std::string &path)
    {
        struct stat st;
        return ::stat(path.c_str(), &st) == 0;
    }

    inline long long file_size(const std::string &path)
    {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0)
            return -1;
        return static_cast<long long>(st.st_size);
    }

    // Polls cond() every 10ms until it returns true or timeout_ms elapses.
    template <typename F>
    bool wait_until(F cond, int timeout_ms)
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (cond())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return cond();
    }

    // --- TempDir --------------------------------------------------------------

    class TempDir
    {
    public:
        TempDir()
        {
            char tmpl[] = "/tmp/respstore_test_XXXXXX";
            char *p = mkdtemp(tmpl);
            if (p == nullptr)
                throw std::runtime_error("mkdtemp failed");
            path_ = p;
        }
        ~TempDir()
        {
            if (!path_.empty() && std::getenv("RESPSTORE_KEEP_TMP") == nullptr)
            {
                nftw(
                    path_.c_str(),
                    [](const char *fpath, const struct stat *, int, struct FTW *) -> int
                    { return ::remove(fpath); },
                    16, FTW_DEPTH | FTW_PHYS);
            }
        }
        TempDir(const TempDir &) = delete;
        TempDir &operator=(const TempDir &) = delete;

        const std::string &path() const { return path_; }
        std::string file(const std::string &name) const { return path_ + "/" + name; }

    private:
        std::string path_;
    };

    // --- Ports ------------------------------------------------------------------

    // Binds to port 0 so the kernel picks a free port, reads it back, closes.
    // There is a small race (another process could take the port before the
    // server binds it); acceptable for tests and the usual approach.
    inline int find_free_port()
    {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            ::close(fd);
            throw std::runtime_error("bind to port 0 failed");
        }
        socklen_t len = sizeof(addr);
        ::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
        int port = ntohs(addr.sin_port);
        ::close(fd);
        return port;
    }

    inline int connect_to(int port)
    {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            ::close(fd);
            return -1;
        }
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return fd;
    }

    // --- RESP replies -------------------------------------------------------------

    struct Reply
    {
        enum class Type
        {
            Simple,
            Error,
            Integer,
            Bulk,
            Nil,
            Array,
            Timeout // no reply arrived within the read timeout (or connection closed)
        };
        Type type = Type::Timeout;
        std::string str;        // Simple, Error, Bulk
        long long integer = 0;  // Integer
        std::vector<Reply> elems; // Array

        bool is_ok() const { return type == Type::Simple && str == "OK"; }
        bool is_nil() const { return type == Type::Nil; }
        bool is_error() const { return type == Type::Error; }
        bool is_bulk(const std::string &s) const { return type == Type::Bulk && str == s; }
        bool is_int(long long n) const { return type == Type::Integer && integer == n; }

        // Flattens an array of bulk strings, for easy comparisons.
        std::vector<std::string> strings() const
        {
            std::vector<std::string> out;
            for (const auto &e : elems)
                out.push_back(e.str);
            return out;
        }

        std::string describe() const
        {
            switch (type)
            {
            case Type::Simple:
                return "+" + str;
            case Type::Error:
                return "-" + str;
            case Type::Integer:
                return ":" + std::to_string(integer);
            case Type::Bulk:
                return "$" + (str.size() > 64 ? str.substr(0, 64) + "...(" + std::to_string(str.size()) + " bytes)" : str);
            case Type::Nil:
                return "(nil)";
            case Type::Array:
            {
                std::string s = "[";
                for (size_t i = 0; i < elems.size(); ++i)
                    s += (i ? ", " : "") + elems[i].describe();
                return s + "]";
            }
            case Type::Timeout:
                return "(timeout)";
            }
            return "?";
        }
    };

    inline std::string encode_command(const std::vector<std::string> &args)
    {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto &a : args)
        {
            out += "$" + std::to_string(a.size()) + "\r\n";
            out += a;
            out += "\r\n";
        }
        return out;
    }

    // --- RespClient -----------------------------------------------------------------

    // Blocking client. Reads are buffered and bounded by a per-socket
    // receive timeout (SO_RCVTIMEO), so a server that stops replying makes a
    // test fail with Type::Timeout instead of hanging ctest forever.
    class RespClient
    {
    public:
        RespClient() = default;
        explicit RespClient(int port, int timeout_ms = 5000) { connect(port, timeout_ms); }
        ~RespClient() { close(); }
        RespClient(const RespClient &) = delete;
        RespClient &operator=(const RespClient &) = delete;

        bool connect(int port, int timeout_ms = 5000)
        {
            close();
            fd_ = connect_to(port);
            if (fd_ < 0)
                return false;
            set_timeout(timeout_ms);
            return true;
        }

        void set_timeout(int timeout_ms)
        {
            timeval tv{};
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }

        bool connected() const { return fd_ >= 0; }
        int fd() const { return fd_; }

        void close()
        {
            if (fd_ >= 0)
                ::close(fd_);
            fd_ = -1;
            buf_.clear();
            pos_ = 0;
        }

        bool send_raw(const std::string &bytes)
        {
            size_t off = 0;
            while (off < bytes.size())
            {
                ssize_t n = ::send(fd_, bytes.data() + off, bytes.size() - off, MSG_NOSIGNAL);
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                off += static_cast<size_t>(n);
            }
            return true;
        }

        bool send_command(const std::vector<std::string> &args) { return send_raw(encode_command(args)); }

        Reply cmd(const std::vector<std::string> &args)
        {
            if (!send_command(args))
                return Reply{};
            return read_reply();
        }

        // Reads exactly one RESP reply.
        Reply read_reply()
        {
            Reply r;
            std::string line;
            if (!read_line(line) || line.empty())
                return r;
            char t = line[0];
            std::string rest = line.substr(1);
            switch (t)
            {
            case '+':
                r.type = Reply::Type::Simple;
                r.str = rest;
                return r;
            case '-':
                r.type = Reply::Type::Error;
                r.str = rest;
                return r;
            case ':':
                r.type = Reply::Type::Integer;
                r.integer = std::stoll(rest);
                return r;
            case '$':
            {
                long long len = std::stoll(rest);
                if (len < 0)
                {
                    r.type = Reply::Type::Nil;
                    return r;
                }
                std::string data;
                if (!read_exact(static_cast<size_t>(len) + 2, data))
                    return r;
                r.type = Reply::Type::Bulk;
                r.str = data.substr(0, static_cast<size_t>(len));
                return r;
            }
            case '*':
            {
                long long n = std::stoll(rest);
                if (n < 0)
                {
                    r.type = Reply::Type::Nil;
                    return r;
                }
                r.type = Reply::Type::Array;
                for (long long i = 0; i < n; ++i)
                {
                    Reply e = read_reply();
                    if (e.type == Reply::Type::Timeout)
                        return Reply{};
                    r.elems.push_back(std::move(e));
                }
                return r;
            }
            default:
                return r;
            }
        }

        // Reads raw bytes until `len` bytes are collected or a timeout hits.
        bool read_exact(size_t len, std::string &out)
        {
            out.clear();
            out.reserve(len);
            while (out.size() < len)
            {
                if (pos_ < buf_.size())
                {
                    size_t take = std::min(len - out.size(), buf_.size() - pos_);
                    out.append(buf_, pos_, take);
                    pos_ += take;
                    continue;
                }
                if (!fill())
                    return false;
            }
            return true;
        }

        // Reads one CRLF-terminated line (without the CRLF). Used by tests
        // that speak the replication handshake, whose snapshot payload is
        // not a normal RESP reply.
        bool read_text_line(std::string &line) { return read_line(line); }

    private:
        bool fill()
        {
            if (pos_ >= buf_.size())
            {
                buf_.clear();
                pos_ = 0;
            }
            char tmp[65536];
            while (true)
            {
                ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
                if (n > 0)
                {
                    buf_.append(tmp, static_cast<size_t>(n));
                    return true;
                }
                if (n < 0 && errno == EINTR)
                    continue;
                return false; // timeout, EOF or error
            }
        }

        bool read_line(std::string &line)
        {
            while (true)
            {
                size_t crlf = buf_.find("\r\n", pos_);
                if (crlf != std::string::npos)
                {
                    line = buf_.substr(pos_, crlf - pos_);
                    pos_ = crlf + 2;
                    return true;
                }
                if (!fill())
                    return false;
            }
        }

        int fd_ = -1;
        std::string buf_;
        size_t pos_ = 0;
    };

    // --- ServerProcess ----------------------------------------------------------------

#ifdef RESPSTORE_BINARY
    // Runs the real server binary as a child process with its working
    // directory (and data directory) set to `dir`. stdout and stderr go to
    // dir/server.log so tests can assert on warnings and fatal messages.
    class ServerProcess
    {
    public:
        ServerProcess(const std::string &dir, int port, std::vector<std::string> extra_args = {},
                      std::vector<std::pair<std::string, std::string>> env = {})
            : dir_(dir), port_(port), extra_args_(std::move(extra_args)), env_(std::move(env))
        {
        }
        ~ServerProcess() { kill9(); }
        ServerProcess(const ServerProcess &) = delete;
        ServerProcess &operator=(const ServerProcess &) = delete;

        // Starts the child and waits until the port accepts connections.
        // Returns false if the process exits early or the port never opens.
        bool start(int timeout_ms = 10000)
        {
            exit_status_ = -1;
            pid_ = ::fork();
            if (pid_ < 0)
                return false;
            if (pid_ == 0)
            {
                if (::chdir(dir_.c_str()) != 0)
                    _exit(127);
                int log = ::open("server.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
                if (log >= 0)
                {
                    ::dup2(log, 1);
                    ::dup2(log, 2);
                    ::close(log);
                }
                for (const auto &kv : env_)
                    ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
                std::vector<std::string> argv_s = {RESPSTORE_BINARY, "--port", std::to_string(port_),
                                                   "--dir", dir_};
                for (const auto &a : extra_args_)
                    argv_s.push_back(a);
                std::vector<char *> argv;
                for (auto &s : argv_s)
                    argv.push_back(s.data());
                argv.push_back(nullptr);
                ::execv(RESPSTORE_BINARY, argv.data());
                _exit(127);
            }
            return wait_until([this]()
                              {
                if (!alive())
                    return true; // stop waiting; checked below
                int fd = connect_to(port_);
                if (fd >= 0)
                {
                    ::close(fd);
                    return true;
                }
                return false; },
                              timeout_ms) &&
                   alive();
        }

        // True while the child has not exited. Reaps it if it has.
        bool alive()
        {
            if (pid_ <= 0)
                return false;
            int status = 0;
            pid_t r = ::waitpid(pid_, &status, WNOHANG);
            if (r == pid_)
            {
                exit_status_ = status;
                pid_ = -1;
                return false;
            }
            return true;
        }

        // Crash: SIGKILL, no chance to flush or clean up.
        void kill9()
        {
            if (pid_ > 0)
            {
                ::kill(pid_, SIGKILL);
                int status = 0;
                ::waitpid(pid_, &status, 0);
                exit_status_ = status;
                pid_ = -1;
            }
        }

        // Graceful: SIGTERM, then wait up to timeout_ms. Returns true if the
        // process exited on its own within the timeout (it is SIGKILLed
        // otherwise, and false is returned).
        bool terminate(int timeout_ms = 5000)
        {
            if (pid_ <= 0)
                return true;
            ::kill(pid_, SIGTERM);
            bool exited = wait_until([this]()
                                     { return !alive(); },
                                     timeout_ms);
            if (!exited)
                kill9();
            return exited;
        }

        // Waits for the child to exit on its own (e.g. a FATAL at startup).
        bool wait_exit(int timeout_ms = 5000)
        {
            return wait_until([this]()
                              { return !alive(); },
                              timeout_ms);
        }

        pid_t pid() const { return pid_; }
        int port() const { return port_; }
        int exit_status() const { return exit_status_; }
        int exit_code() const { return WIFEXITED(exit_status_) ? WEXITSTATUS(exit_status_) : -1; }
        std::string log() const { return read_file(dir_ + "/server.log"); }

    private:
        std::string dir_;
        int port_;
        std::vector<std::string> extra_args_;
        std::vector<std::pair<std::string, std::string>> env_;
        pid_t pid_ = -1;
        int exit_status_ = -1;
    };
#endif

} // namespace test_util
