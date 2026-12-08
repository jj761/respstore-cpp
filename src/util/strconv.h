#pragma once

#include <cstdint>
#include <limits>
#include <string_view>

// Strict decimal integer parsing with exactly Redis's rules (string2ll):
// "0", or an optional '-' followed by a non-zero digit and more digits. No
// '+', no leading zeros ("080"), no "-0", no whitespace, no overflow.
//
// std::from_chars alone is too lenient: it accepts "080" as 80, so
// "APPEND k 0; APPEND k 80; INCR k" returned 81 where Redis replies
// "ERR value is not an integer" (found by the differential test).
inline bool parse_redis_int(std::string_view s, long long &out)
{
    if (s.empty() || s.size() > 20)
        return false;
    if (s.size() == 1 && s[0] == '0')
    {
        out = 0;
        return true;
    }
    size_t i = 0;
    bool negative = false;
    if (s[0] == '-')
    {
        negative = true;
        i = 1;
        if (s.size() == 1)
            return false;
    }
    if (s[i] < '1' || s[i] > '9')
        return false;
    uint64_t v = 0;
    for (; i < s.size(); ++i)
    {
        if (s[i] < '0' || s[i] > '9')
            return false;
        uint64_t digit = static_cast<uint64_t>(s[i] - '0');
        if (v > (std::numeric_limits<uint64_t>::max() - digit) / 10)
            return false;
        v = v * 10 + digit;
    }
    const uint64_t max_pos = static_cast<uint64_t>(std::numeric_limits<long long>::max());
    if (negative)
    {
        if (v > max_pos + 1)
            return false;
        out = v == max_pos + 1 ? std::numeric_limits<long long>::min() : -static_cast<long long>(v);
    }
    else
    {
        if (v > max_pos)
            return false;
        out = static_cast<long long>(v);
    }
    return true;
}
