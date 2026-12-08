#include "resp_parser.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>

namespace
{

    // Sanity caps to prevent a malicious/broken client from making us wait
    // indefinitely on an absurd promised length. Values match real Redis
    // defaults (proto-max-bulk-len = 512MB); the array cap is a conservative
    // round number, not from a spec.
    constexpr long long kMaxArrayLen = 1024 * 1024;        // 1M elements
    constexpr long long kMaxBulkLen = 512LL * 1024 * 1024; // 512MB

    // Finds "\r\n" starting at or after `from`. Returns std::string::npos if not
    // found in the buffer yet (caller should treat that as Incomplete, not an
    // error -- the terminator may simply not have arrived yet).
    size_t find_crlf(const std::string &buf, size_t from)
    {
        return buf.find("\r\n", from);
    }

    // Strictly parses a signed integer from buf[start, end). Rejects empty
    // input, leading '+', whitespace, and any non-digit characters -- RESP
    // length fields have no legitimate reason to contain any of those, and
    // being strict here is what catches a genuinely malformed length field
    // rather than silently misinterpreting it.
    bool parse_strict_integer(const std::string &buf, size_t start, size_t end, long long &out)
    {
        if (start >= end)
            return false; // empty field, e.g. "*\r\n"

        auto [ptr, ec] = std::from_chars(buf.data() + start, buf.data() + end, out);
        if (ec != std::errc())
            return false;
        if (ptr != buf.data() + end)
            return false; // trailing junk after the digits

        return true;
    }

    // Longest inline command line accepted (Redis uses the same 64 KB).
    constexpr size_t kMaxInlineLen = 64 * 1024;

    int hex_value(char c)
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    bool is_space(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    }

    // Splits an inline command line into arguments with the same rules as
    // Redis (sdssplitargs): whitespace separates arguments; "double quotes"
    // allow \n \r \t \b \a \\ \" and \xHH escapes; 'single quotes' allow \'
    // only. A closing quote must be followed by whitespace or the end of the
    // line. Returns false on unbalanced quotes.
    bool split_inline_args(const std::string &line, std::vector<std::string> &out)
    {
        size_t i = 0;
        const size_t n = line.size();
        while (true)
        {
            while (i < n && is_space(line[i]))
                ++i;
            if (i >= n)
                return true;

            std::string arg;
            bool in_double = false;
            bool in_single = false;
            bool done = false;
            while (!done)
            {
                if (in_double)
                {
                    if (i >= n)
                        return false; // unterminated
                    char c = line[i];
                    if (c == '\\' && i + 3 < n && line[i + 1] == 'x' && hex_value(line[i + 2]) >= 0 &&
                        hex_value(line[i + 3]) >= 0)
                    {
                        arg += static_cast<char>(hex_value(line[i + 2]) * 16 + hex_value(line[i + 3]));
                        i += 4;
                        continue;
                    }
                    if (c == '\\' && i + 1 < n)
                    {
                        char e = line[i + 1];
                        switch (e)
                        {
                        case 'n':
                            arg += '\n';
                            break;
                        case 'r':
                            arg += '\r';
                            break;
                        case 't':
                            arg += '\t';
                            break;
                        case 'b':
                            arg += '\b';
                            break;
                        case 'a':
                            arg += '\a';
                            break;
                        default:
                            arg += e;
                            break;
                        }
                        i += 2;
                        continue;
                    }
                    if (c == '"')
                    {
                        if (i + 1 < n && !is_space(line[i + 1]))
                            return false; // closing quote must end the argument
                        ++i;
                        done = true;
                        continue;
                    }
                    arg += c;
                    ++i;
                }
                else if (in_single)
                {
                    if (i >= n)
                        return false;
                    char c = line[i];
                    if (c == '\\' && i + 1 < n && line[i + 1] == '\'')
                    {
                        arg += '\'';
                        i += 2;
                        continue;
                    }
                    if (c == '\'')
                    {
                        if (i + 1 < n && !is_space(line[i + 1]))
                            return false;
                        ++i;
                        done = true;
                        continue;
                    }
                    arg += c;
                    ++i;
                }
                else
                {
                    if (i >= n || is_space(line[i]))
                    {
                        done = true;
                        continue;
                    }
                    char c = line[i];
                    if (c == '"')
                        in_double = true;
                    else if (c == '\'')
                        in_single = true;
                    else
                        arg += c;
                    ++i;
                }
            }
            out.push_back(std::move(arg));
        }
    }

    // Inline command (telnet / nc style) starting at `pos`: one line of
    // space-separated arguments ended by LF (an optional CR before it is
    // dropped). On Complete, `next` is the offset just past the line. An
    // empty line gives Complete with no arguments, which the caller skips,
    // as Redis does.
    ParseOutcome parse_inline_at(const std::string &buf, size_t pos, size_t &next)
    {
        size_t nl = buf.find('\n', pos);
        if (nl == std::string::npos)
        {
            if (buf.size() - pos > kMaxInlineLen)
                return {ParseResult::ProtocolError, {}, "too big inline request"};
            return {ParseResult::Incomplete, {}, {}};
        }
        size_t end = nl;
        if (end > pos && buf[end - 1] == '\r')
            --end;
        std::vector<std::string> args;
        if (!split_inline_args(buf.substr(pos, end - pos), args))
            return {ParseResult::ProtocolError, {}, "unbalanced quotes in request"};
        next = nl + 1;
        return {ParseResult::Complete, std::move(args), {}};
    }

    // Consumed bytes are dropped here, once per batch (when the parser runs
    // out of complete commands), instead of after every command. Erasing the
    // front of the buffer after each of P pipelined commands moved O(P^2)
    // bytes in total (F19).
    ParseOutcome incomplete(ClientConnection &conn)
    {
        if (conn.parse_cursor > 0)
        {
            conn.read_buffer.erase(0, conn.parse_cursor);
            conn.parse_cursor = 0;
        }
        return {ParseResult::Incomplete, {}, {}};
    }

    // Marks everything before `end` as consumed. A fully consumed buffer is
    // simply cleared, which costs nothing.
    void consume(ClientConnection &conn, size_t end)
    {
        if (end >= conn.read_buffer.size())
        {
            conn.read_buffer.clear();
            conn.parse_cursor = 0;
        }
        else
        {
            conn.parse_cursor = end;
        }
    }

} // namespace

ParseOutcome try_parse_one_command(ClientConnection &conn)
{
    const std::string &buf = conn.read_buffer;

    // Inline commands: anything that does not start with '*' (F16). Empty
    // lines are skipped.
    while (conn.parse_cursor < buf.size() && buf[conn.parse_cursor] != '*')
    {
        if (!conn.allow_inline)
            return {ParseResult::ProtocolError, {}, "expected '*' to start a command array"};
        size_t next = 0;
        ParseOutcome out = parse_inline_at(buf, conn.parse_cursor, next);
        if (out.result == ParseResult::Incomplete)
            return incomplete(conn);
        if (out.result == ParseResult::ProtocolError)
            return out;
        consume(conn, next);
        if (!out.command.empty())
            return out;
    }

    size_t pos = conn.parse_cursor;
    if (pos >= buf.size())
        return incomplete(conn);

    // --- Array header: "*<count>\r\n" ---------------------------------
    size_t header_end = find_crlf(buf, pos + 1);
    if (header_end == std::string::npos)
    {
        return incomplete(conn);
    }

    long long num_elements = 0;
    if (!parse_strict_integer(buf, pos + 1, header_end, num_elements))
    {
        return {ParseResult::ProtocolError, {}, "malformed array length: not a valid integer"};
    }
    if (num_elements <= 0)
    {
        // Client requests are always non-empty arrays of bulk strings.
        // Reject <= 0 (including the RESP null-array "*-1" and empty "*0")
        // as invalid in this context rather than silently accepting a
        // no-op command.
        return {ParseResult::ProtocolError, {}, "array length must be a positive integer for a command"};
    }
    if (num_elements > kMaxArrayLen)
    {
        return {ParseResult::ProtocolError, {}, "array length exceeds maximum allowed elements"};
    }

    size_t cursor = header_end + 2; // past the array header's \r\n

    std::vector<std::string> elements;
    // Do not trust the declared count for the allocation: "*1000000\r\n"
    // alone would otherwise reserve tens of MB on every parse attempt while
    // the rest of the command trickles in.
    elements.reserve(static_cast<size_t>(std::min<long long>(num_elements, 16)));

    // --- Each element: "$<len>\r\n<len bytes>\r\n" ----------------------
    for (long long i = 0; i < num_elements; ++i)
    {
        if (cursor >= buf.size())
        {
            return incomplete(conn);
        }
        if (buf[cursor] != '$')
        {
            return {ParseResult::ProtocolError, {}, "expected '$' to start a bulk string"};
        }

        size_t bulk_header_end = find_crlf(buf, cursor + 1);
        if (bulk_header_end == std::string::npos)
        {
            return incomplete(conn);
        }

        long long len = 0;
        if (!parse_strict_integer(buf, cursor + 1, bulk_header_end, len))
        {
            return {ParseResult::ProtocolError, {}, "malformed bulk string length: not a valid integer"};
        }
        if (len < 0)
        {
            // $-1 (null bulk string) is a valid *reply* encoding but has no
            // legitimate meaning inside a client command array.
            return {ParseResult::ProtocolError, {}, "negative bulk string length is not valid in a command"};
        }
        if (len > kMaxBulkLen)
        {
            return {ParseResult::ProtocolError, {}, "bulk string length exceeds maximum allowed size"};
        }

        size_t data_start = bulk_header_end + 2;
        size_t data_end = data_start + static_cast<size_t>(len);
        size_t terminator_end = data_end + 2; // must be followed by \r\n

        if (buf.size() < terminator_end)
        {
            return incomplete(conn);
        }
        if (buf[data_end] != '\r' || buf[data_end + 1] != '\n')
        {
            // The declared length didn't land us on a CRLF -- the
            // declared length and the actual content disagree.
            return {ParseResult::ProtocolError, {}, "bulk string length does not match terminating CRLF"};
        }

        elements.emplace_back(buf, data_start, static_cast<size_t>(len));
        cursor = terminator_end;
    }

    // --- Success: advance past the command and hand it back -------------
    consume(conn, cursor);

    return {ParseResult::Complete, std::move(elements), {}};
}

// ---------------------------------------------------------------------------
// RESP encoding.
// ---------------------------------------------------------------------------
std::string encode_simple_string(const std::string &s)
{
    return "+" + s + "\r\n";
}

std::string encode_error(const std::string &s)
{
    return "-" + s + "\r\n";
}

std::string encode_integer(long long n)
{
    return ":" + std::to_string(n) + "\r\n";
}

std::string encode_bulk_string(const std::string &s)
{
    return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
}

std::string encode_null_bulk_string()
{
    return "$-1\r\n";
}

std::string encode_null_array()
{
    return "*-1\r\n";
}

std::string encode_resp_array(const std::vector<std::string> &items)
{
    // One allocation for the whole array, instead of several temporary
    // strings per argument through encode_bulk_string() (F23).
    std::string out;
    append_resp_array(out, items);
    return out;
}

namespace
{
    // Appends a RESP length header such as "$64\r\n" or "*3\r\n".
    // std::to_chars, not snprintf: snprintf cost about 480 instructions per
    // header, four of them per SET record in the AOF (F23).
    void append_length_header(std::string &out, char type, size_t length)
    {
        char header[24];
        header[0] = type;
        char *end = std::to_chars(header + 1, header + sizeof(header) - 2, length).ptr;
        end[0] = '\r';
        end[1] = '\n';
        out.append(header, static_cast<size_t>(end + 2 - header));
    }
} // namespace

void append_bulk_string(std::string &out, const std::string &s)
{
    out.reserve(out.size() + s.size() + 24);
    append_length_header(out, '$', s.size());
    out.append(s);
    out.append("\r\n", 2);
}

void append_resp_array(std::string &out, const std::vector<std::string> &items)
{
    size_t total = 16;
    for (const auto &item : items)
        total += item.size() + 16;
    out.reserve(out.size() + total);
    append_length_header(out, '*', items.size());
    for (const auto &item : items)
        append_bulk_string(out, item);
}
