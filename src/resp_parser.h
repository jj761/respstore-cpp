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
//
// is_master_link (added Phase 2): true only for the one connection a
// follower uses to talk to its leader. Not used by anything yet -- Phase 2's
// execute_command deliberately does NOT wire in the read-only-follower check
// that references it, since no replication role concept exists in the
// codebase yet. Added now so the struct doesn't need another mid-project
// move when Phase 6 needs it, same rationale as is_replica_connection.
// ---------------------------------------------------------------------------
struct ClientConnection
{
    int fd = -1;
    std::string read_buffer;
    size_t parse_cursor = 0;
    std::string write_buffer;
    bool write_buffer_full = false;
    bool is_replica_connection = false;
    bool is_master_link = false;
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

// ---------------------------------------------------------------------------
// RESP encoding (Phase 2 addition). Pure functions, no dependency on
// ClientConnection -- callers append the returned string onto
// conn.write_buffer themselves. encode_resp_array is here (not just
// per-type helpers) because Phase 5 (AOF) reuses it verbatim to log write
// commands in wire format, per the plan.
// ---------------------------------------------------------------------------
std::string encode_simple_string(const std::string &s);
std::string encode_error(const std::string &s);
std::string encode_integer(long long n);
std::string encode_bulk_string(const std::string &s);
std::string encode_null_bulk_string();
std::string encode_null_array();
std::string encode_resp_array(const std::vector<std::string> &items);