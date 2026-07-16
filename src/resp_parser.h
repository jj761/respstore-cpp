#pragma once

#include <string>
#include <vector>
#include <optional>
#include <cstddef>

// ---------------------------------------------------------------------------
// ClientConnection
//
// Per-connection state. read_buffer accumulates raw bytes as they arrive from
// recv(); parse_cursor tracks how far into read_buffer we've successfully
// parsed. write_buffer/write_buffer_full are for Phase 3's EPOLLOUT
// backpressure handling and are unused by the parser itself, included here
// now so the struct doesn't need to move later.
// ---------------------------------------------------------------------------
struct ClientConnection
{
    int fd = -1;
    std::string read_buffer;
    size_t parse_cursor = 0;
    std::string write_buffer;
    bool write_buffer_full = false;
    bool is_replica_connection = false;
};

// ---------------------------------------------------------------------------
// ParseResult / ParseOutcome
//
// Three-way result, deliberately chosen over optional+exception: parsing a
// malformed command from a client is routine, expected input handling, not
// an exceptional condition, so it's modeled as a normal return value the
// caller must explicitly switch on.
// ---------------------------------------------------------------------------
enum class ParseResult
{
    Incomplete,   // not enough bytes yet in the buffer — wait for more recv()
    Complete,     // one full command parsed successfully
    ProtocolError // malformed input — caller should close the connection
};

struct ParseOutcome
{
    ParseResult result;
    std::vector<std::string> command; // populated only when result == Complete
    std::string error_message;        // populated only when result == ProtocolError
};

// Attempts to parse exactly one complete RESP command (an array of bulk
// strings, e.g. "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n") from conn.read_buffer.
//
// - On Complete: the parsed command is returned, and conn.read_buffer /
//   conn.parse_cursor are compacted (consumed bytes erased, cursor reset to
//   0) so the caller can immediately call this again to check for a second
//   pipelined command in the same buffer.
// - On Incomplete: conn.read_buffer and conn.parse_cursor are left exactly
//   as they were. The same bytes will be re-examined, together with
//   whatever new bytes arrive, on the next call.
// - On ProtocolError: conn.read_buffer / conn.parse_cursor are left
//   unmodified. The caller is expected to close the connection; this
//   function does not attempt to resynchronize mid-stream, since after a
//   malformed length field there is no reliable way to know where the next
//   valid command would begin.
[[nodiscard]] ParseOutcome try_parse_one_command(ClientConnection &conn);