#include "resp_parser.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{

    int g_failures = 0;
    int g_total = 0;

    // Deliberate deviation from "plain asserts": a bare assert() aborts on the
    // first failure and prints nothing useful about which case broke. This
    // records a pass/fail per case, prints both, and lets the whole suite run
    // so one failure doesn't hide the next -- more informative for the same
    // "no external framework" constraint.
    void check(bool condition, const std::string &test_name)
    {
        g_total++;
        if (condition)
        {
            std::printf("[PASS] %s\n", test_name.c_str());
        }
        else
        {
            std::printf("[FAIL] %s\n", test_name.c_str());
            g_failures++;
        }
    }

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

int main()
{
    test_single_recv();
    test_byte_by_byte();
    test_pipelined_commands();
    test_malformed_array_length();
    test_negative_array_length();
    test_mismatched_bulk_length();
    test_genuinely_incomplete_is_not_an_error();

    std::printf("\n%d/%d checks passed\n", g_total - g_failures, g_total);

    return g_failures == 0 ? 0 : 1;
}