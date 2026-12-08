#pragma once
#include <string>
#include <vector>
#include <optional>
#include <cstddef>
#include <cstdint>
// ---------------------------------------------------------------------------
// ClientConnection
//
// Per-connection state. read_buffer accumulates raw bytes as they arrive from
// recv(); parse_cursor tracks how far into read_buffer we've successfully
// parsed.
//
// Output (WP1): command handlers append replies to write_buffer. The server
// sends from write_buffer[write_offset..] and keeps whatever the kernel did
// not accept, registering EPOLLOUT until it drains. write_offset avoids
// erasing the front of a large buffer after every partial send; the buffer
// is reset once fully sent (or compacted once more than half is consumed).
//
// epoll_events is the interest mask currently registered for fd, so the
// server only calls epoll_ctl(MOD) when it actually changes. peer_closed is
// set when recv() returns 0: the client will send nothing more, but replies
// to commands it already sent are still delivered before closing.
//
// is_master_link / is_replica_connection: replication roles of this
// connection (see replication.h). replica_allowance is the size of the
// snapshot queued for a new replica, which may sit in the output buffer on
// top of the normal replica limit. pending_close marks a connection that
// will be closed at the end of the current event-loop pass.
// ---------------------------------------------------------------------------
struct ClientConnection
{
    int fd = -1;
    std::string read_buffer;
    size_t parse_cursor = 0;
    std::string write_buffer;
    size_t write_offset = 0;
    uint32_t epoll_events = 0;
    bool peer_closed = false;
    bool close_after_flush = false;
    bool is_replica_connection = false;
    bool is_master_link = false;
    bool pending_close = false;
    // Inline commands (telnet style) are accepted from clients, but not
    // when replaying the AOF or reading the replication stream, where a
    // line that is not a RESP array can only mean corruption.
    bool allow_inline = true;
    size_t replica_allowance = 0;

    size_t pending_output() const { return write_buffer.size() - write_offset; }
    // Bytes received but not yet parsed into a command.
    size_t unparsed_input() const { return read_buffer.size() - parse_cursor; }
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
// Attempts to parse exactly one complete command from conn.read_buffer,
// starting at conn.parse_cursor: a RESP array of bulk strings (e.g.
// "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n") or, if conn.allow_inline, an
// inline command line.
//
// - On Complete: the parsed command is returned and parse_cursor moves past
//   it, so the caller can call again for the next pipelined command. The
//   consumed bytes are not erased yet (that would make a pipeline of P
//   commands cost O(P^2) memmove), except that a fully consumed buffer is
//   cleared at once.
// - On Incomplete: the consumed prefix is dropped (read_buffer then holds
//   only the unparsed tail and parse_cursor is 0). The tail will be
//   re-examined, together with whatever new bytes arrive, on the next call.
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

// Append-in-place variants used on the reply path: they write straight into
// the connection's output buffer instead of building a temporary string and
// copying it, which matters for multi-megabyte values.
void append_bulk_string(std::string &out, const std::string &s);
void append_resp_array(std::string &out, const std::vector<std::string> &items);