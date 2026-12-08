#include "test_util.h"
#include "resp_parser.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{


    // Deliberate deviation from "plain asserts": a bare assert() aborts on the
    // first failure and prints nothing useful about which case broke. This
    // records a pass/fail per case, prints both, and lets the whole suite run
    // so one failure doesn't hide the next -- more informative for the same
    // "no external framework" constraint.

    bool commands_equal(const std::vector<std::string> &a, const std::vector<std::string> &b)
    {
        return a == b;
    }

} // namespace

// ---------------------------------------------------------------------------
// Case 1: a command delivered in a single recv() / buffer append.
// ---------------------------------------------------------------------------
void test_single_recv()
{
    ClientConnection conn;
    conn.read_buffer = "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n";

    ParseOutcome out = try_parse_one_command(conn);

    check(out.result == ParseResult::Complete, "single_recv: result is Complete");
    check(commands_equal(out.command, {"GET", "foo"}), "single_recv: command contents correct");
    check(conn.read_buffer.empty(), "single_recv: buffer fully consumed and compacted");
    check(conn.parse_cursor == 0, "single_recv: parse_cursor reset after compaction");
}

// ---------------------------------------------------------------------------
// Case 2: the same command delivered one byte at a time across many
// recv() calls. This is the case most likely to expose cursor bugs that
// case 1 would never catch.
// ---------------------------------------------------------------------------
void test_byte_by_byte()
{
    ClientConnection conn;
    const std::string full_command = "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n";

    ParseOutcome out;
    bool completed_exactly_once = false;
    int complete_count = 0;

    for (char c : full_command)
    {
        conn.read_buffer.push_back(c);
        out = try_parse_one_command(conn);

        if (out.result == ParseResult::Complete)
        {
            complete_count++;
            completed_exactly_once = (complete_count == 1);
        }
        else
        {
            check(out.result == ParseResult::Incomplete,
                  "byte_by_byte: no ProtocolError while data is merely partial");
        }
    }

    check(complete_count == 1, "byte_by_byte: exactly one Complete result, on the final byte");
    check(completed_exactly_once, "byte_by_byte: Complete did not fire early");
    check(commands_equal(out.command, {"GET", "foo"}),
          "byte_by_byte: final parsed command contents correct");
}

// ---------------------------------------------------------------------------
// Case 3: two full commands concatenated in a single buffer append
// (pipelining). Both should be extractable via two successive calls.
// ---------------------------------------------------------------------------
void test_pipelined_commands()
{
    ClientConnection conn;
    conn.read_buffer =
        "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n"
        "*3\r\n$3\r\nSET\r\n$3\r\nbar\r\n$3\r\nbaz\r\n";

    ParseOutcome first = try_parse_one_command(conn);
    check(first.result == ParseResult::Complete, "pipelined: first command parses as Complete");
    check(commands_equal(first.command, {"GET", "foo"}), "pipelined: first command contents correct");

    ParseOutcome second = try_parse_one_command(conn);
    check(second.result == ParseResult::Complete, "pipelined: second command parses as Complete");
    check(commands_equal(second.command, {"SET", "bar", "baz"}),
          "pipelined: second command contents correct");

    check(conn.read_buffer.empty(), "pipelined: buffer empty after both commands consumed");
}

// ---------------------------------------------------------------------------
// Case 4: malformed array length field (not a valid integer).
//
// Note: the original Phase 1 spec described this case as "claims 3
// elements, sends 2" -- that is actually indistinguishable from a slow
// client still mid-stream, and correctly resolves to Incomplete, not
// ProtocolError. The real malformed-length case is a length field that
// isn't parseable as a valid integer at all, which is what's tested here.
// ---------------------------------------------------------------------------
void test_malformed_array_length()
{
    ClientConnection conn;
    conn.read_buffer = "*abc\r\n$3\r\nGET\r\n";

    ParseOutcome out = try_parse_one_command(conn);

    check(out.result == ParseResult::ProtocolError,
          "malformed_array_length: non-numeric length rejected as ProtocolError");
    check(!out.error_message.empty(),
          "malformed_array_length: error message is populated");
}

void test_negative_array_length()
{
    ClientConnection conn;
    conn.read_buffer = "*-5\r\n";

    ParseOutcome out = try_parse_one_command(conn);

    check(out.result == ParseResult::ProtocolError,
          "negative_array_length: negative count rejected as ProtocolError");
}

// ---------------------------------------------------------------------------
// Case 5: a bulk string whose declared length doesn't match the actual
// \r\n-terminated content.
// ---------------------------------------------------------------------------
void test_mismatched_bulk_length()
{
    ClientConnection conn;
    // Declares length 3 ("$3") but the actual token before the next
    // legitimate-looking boundary is "foobar" (6 bytes) -- reading exactly
    // 3 declared bytes lands on "bar", not on a CRLF.
    conn.read_buffer = "*1\r\n$3\r\nfoobar\r\n";

    ParseOutcome out = try_parse_one_command(conn);

    check(out.result == ParseResult::ProtocolError,
          "mismatched_bulk_length: length/content mismatch rejected as ProtocolError");
    check(!out.error_message.empty(),
          "mismatched_bulk_length: error message is populated");
}

// ---------------------------------------------------------------------------
// A genuinely incomplete command (buffer just stops mid-command) must
// resolve as Incomplete, and must leave the buffer/cursor untouched so a
// later call with more bytes appended can pick up correctly. This is the
// regression case for "Incomplete vs malformed" ambiguity discussed before
// writing this parser.
// ---------------------------------------------------------------------------
void test_genuinely_incomplete_is_not_an_error()
{
    ClientConnection conn;
    conn.read_buffer = "*2\r\n$3\r\nGET\r\n$3\r\nfo"; // truncated mid-final-bulk-string

    ParseOutcome out = try_parse_one_command(conn);

    check(out.result == ParseResult::Incomplete,
          "genuinely_incomplete: truncated command resolves as Incomplete, not ProtocolError");
    check(conn.read_buffer == "*2\r\n$3\r\nGET\r\n$3\r\nfo",
          "genuinely_incomplete: buffer left untouched for the next call");
    check(conn.parse_cursor == 0,
          "genuinely_incomplete: parse_cursor left untouched for the next call");

    // Now complete it and confirm it parses correctly on the follow-up call.
    conn.read_buffer += "o\r\n";
    ParseOutcome out2 = try_parse_one_command(conn);
    check(out2.result == ParseResult::Complete,
          "genuinely_incomplete: completes correctly once the rest arrives");
    check(commands_equal(out2.command, {"GET", "foo"}),
          "genuinely_incomplete: completed command contents correct");
}

// Random pipelines of RESP and inline commands, delivered in random byte
// splits (including one byte at a time and everything at once), must parse
// to exactly the commands that were sent, in order, with nothing left over.
static std::string encode_resp(const std::vector<std::string> &args)
{
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto &a : args)
        out += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
    return out;
}

// The AOF and the replication stream store commands as encoded by
// encode_resp_array and append_resp_array; both must produce exactly the
// bytes a client would send, including for empty and binary arguments,
// and for records appended after other data (F23).
static void test_array_encoders()
{
    const std::string binary("a\0b\r\nc", 6);
    const std::vector<std::vector<std::string>> cases = {
        {},
        {"PING"},
        {"SET", "k", ""},
        {"SET", binary, std::string(300, 'x')},
        {"INCR", "counter:000123"},
    };
    for (const auto &args : cases)
    {
        std::string expected = encode_resp(args);
        check(encode_resp_array(args) == expected,
              "encode_resp_array matches the wire format for " + std::to_string(args.size()) + " args");
        std::string out = "prefix";
        append_resp_array(out, args);
        check(out == "prefix" + expected,
              "append_resp_array appends the wire format for " + std::to_string(args.size()) + " args");
    }
}

static void test_random_splits()
{
    unsigned seed = 12345;
    auto next = [&seed]()
    {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) & 0x7fff;
    };
    bool all_ok = true;
    int commands_checked = 0;
    for (int round = 0; round < 300 && all_ok; ++round)
    {
        std::vector<std::vector<std::string>> sent;
        std::string wire;
        int count = 1 + static_cast<int>(next() % 40);
        for (int i = 0; i < count; ++i)
        {
            std::vector<std::string> args;
            int argc = 1 + static_cast<int>(next() % 4);
            bool inline_form = next() % 3 == 0;
            for (int j = 0; j < argc; ++j)
            {
                std::string a;
                int len = static_cast<int>(next() % 12);
                for (int k = 0; k < len; ++k)
                {
                    // Inline arguments: plain printable characters only.
                    // RESP arguments: any byte, including CR, LF and NUL.
                    char c = inline_form ? static_cast<char>('a' + next() % 26) : static_cast<char>(next() % 256);
                    a.push_back(c);
                }
                if (inline_form && a.empty())
                    a = "x";
                args.push_back(a);
            }
            if (inline_form)
            {
                std::string line;
                for (size_t j = 0; j < args.size(); ++j)
                    line += (j ? " " : "") + args[j];
                wire += line + (next() % 2 ? "\r\n" : "\n");
                if (next() % 5 == 0)
                    wire += "\r\n"; // an empty line, which is skipped
            }
            else
            {
                wire += encode_resp(args);
            }
            sent.push_back(args);
        }

        ClientConnection conn;
        std::vector<std::vector<std::string>> got;
        size_t off = 0;
        int mode = static_cast<int>(next() % 3); // 0: 1 byte, 1: random chunks, 2: all at once
        while (off < wire.size() && all_ok)
        {
            size_t take = mode == 0 ? 1 : mode == 2 ? wire.size() : 1 + next() % 64;
            take = std::min(take, wire.size() - off);
            conn.read_buffer.append(wire, off, take);
            off += take;
            while (true)
            {
                ParseOutcome o = try_parse_one_command(conn);
                if (o.result == ParseResult::Incomplete)
                    break;
                if (o.result == ParseResult::ProtocolError)
                {
                    all_ok = false;
                    std::printf("round %d: unexpected protocol error: %s\n", round, o.error_message.c_str());
                    break;
                }
                got.push_back(o.command);
            }
        }
        if (all_ok && (got != sent || !conn.read_buffer.empty() || conn.parse_cursor != 0))
        {
            all_ok = false;
            std::printf("round %d: sent %zu commands, parsed %zu, %zu bytes left\n", round, sent.size(), got.size(),
                        conn.read_buffer.size());
        }
        commands_checked += static_cast<int>(sent.size());
    }
    check(all_ok, "random_splits: 300 random pipelines (" + std::to_string(commands_checked) +
                      " commands, RESP and inline) parse exactly, whatever the byte splits");
}

// A deep pipeline is consumed by advancing the cursor, not by erasing the
// front of the buffer after every command.
static void test_cursor_advances()
{
    ClientConnection conn;
    for (int i = 0; i < 3; ++i)
        conn.read_buffer += encode_resp({"PING"});
    conn.read_buffer += "*1\r\n$4\r\nPI"; // incomplete tail
    size_t total = conn.read_buffer.size();
    ParseOutcome o = try_parse_one_command(conn);
    check(o.result == ParseResult::Complete && conn.read_buffer.size() == total && conn.parse_cursor == 14,
          "cursor: a parsed command advances parse_cursor and leaves the buffer in place");
    bool more = try_parse_one_command(conn).result == ParseResult::Complete;
    more = more && try_parse_one_command(conn).result == ParseResult::Complete;
    check(more, "cursor: the next two pipelined commands parse from the same buffer");
    o = try_parse_one_command(conn);
    check(o.result == ParseResult::Incomplete && conn.read_buffer == "*1\r\n$4\r\nPI" && conn.parse_cursor == 0,
          "cursor: on Incomplete the consumed prefix is dropped once, leaving only the tail");
}

// AOF replay and the replication stream must not accept inline commands.
static void test_inline_can_be_disabled()
{
    ClientConnection conn;
    conn.allow_inline = false;
    conn.read_buffer = "GARBAGE\r\n";
    check(try_parse_one_command(conn).result == ParseResult::ProtocolError,
          "allow_inline=false: a non-RESP line is a protocol error");
}

int main()
{
    test_single_recv();
    test_byte_by_byte();
    test_pipelined_commands();
    test_malformed_array_length();
    test_negative_array_length();
    test_mismatched_bulk_length();
    test_genuinely_incomplete_is_not_an_error();
    test_random_splits();
    test_cursor_advances();
    test_inline_can_be_disabled();
    test_array_encoders();

    return test_summary();
}