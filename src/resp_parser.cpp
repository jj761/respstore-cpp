#include "resp_parser.h"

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

} // namespace

ParseOutcome try_parse_one_command(ClientConnection &conn)
{
    const std::string &buf = conn.read_buffer;
    size_t pos = conn.parse_cursor;

    // --- Array header: "*<count>\r\n" ---------------------------------
    if (pos >= buf.size())
    {
        return {ParseResult::Incomplete, {}, {}};
    }
    if (buf[pos] != '*')
    {
        return {ParseResult::ProtocolError, {}, "expected '*' to start a command array"};
    }

    size_t header_end = find_crlf(buf, pos + 1);
    if (header_end == std::string::npos)
    {
        return {ParseResult::Incomplete, {}, {}};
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
    elements.reserve(static_cast<size_t>(num_elements));

    // --- Each element: "$<len>\r\n<len bytes>\r\n" ----------------------
    for (long long i = 0; i < num_elements; ++i)
    {
        if (cursor >= buf.size())
        {
            return {ParseResult::Incomplete, {}, {}};
        }
        if (buf[cursor] != '$')
        {
            return {ParseResult::ProtocolError, {}, "expected '$' to start a bulk string"};
        }

        size_t bulk_header_end = find_crlf(buf, cursor + 1);
        if (bulk_header_end == std::string::npos)
        {
            return {ParseResult::Incomplete, {}, {}};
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
            return {ParseResult::Incomplete, {}, {}};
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

    // --- Success: compact the buffer and hand back the command ---------
    conn.read_buffer.erase(0, cursor);
    conn.parse_cursor = 0;

    return {ParseResult::Complete, std::move(elements), {}};
}

// ---------------------------------------------------------------------------
// RESP encoding — Phase 2 addition, appended after Phase 1's parser so the
// tested decode logic above is untouched.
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
    std::string out = "*" + std::to_string(items.size()) + "\r\n";
    for (const auto &item : items)
    {
        out += encode_bulk_string(item);
    }
    return out;
}

void append_bulk_string(std::string &out, const std::string &s)
{
    char header[32];
    int n = std::snprintf(header, sizeof(header), "$%zu\r\n", s.size());
    out.reserve(out.size() + static_cast<size_t>(n) + s.size() + 2);
    out.append(header, static_cast<size_t>(n));
    out.append(s);
    out.append("\r\n", 2);
}

void append_resp_array(std::string &out, const std::vector<std::string> &items)
{
    size_t total = 16;
    for (const auto &item : items)
        total += item.size() + 16;
    out.reserve(out.size() + total);
    char header[32];
    int n = std::snprintf(header, sizeof(header), "*%zu\r\n", items.size());
    out.append(header, static_cast<size_t>(n));
    for (const auto &item : items)
        append_bulk_string(out, item);
}
