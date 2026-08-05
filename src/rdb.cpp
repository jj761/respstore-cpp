#include "rdb.h"
#include "command_dispatch.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    const char *const kRdbPath = "respstore.rdb";
    const char *const kRdbTmpPath = "respstore.rdb.tmp";
    const char kMagic[8] = {'R', 'E', 'S', 'P', 'R', 'D', 'B', '1'};

    // Defensive guard mirroring aof.cpp's g_replaying flag. load_raw() on
    // each store bypasses command dispatch entirely -- nothing currently
    // calls aof_log() from within the rdb_load() loop below, so nothing
    // currently reads this flag. It exists so that if code is ever added
    // to this loop that could indirectly reach aof_log(), that code has an
    // existing flag to check rather than needing to invent one under
    // pressure. Same rationale as AOF's g_replaying, stated explicitly
    // rather than left implicit.
    bool g_loading_rdb = false;

    enum class RdbType : uint8_t
    {
        String = 0,
        Hash = 1,
        List = 2,
        Zset = 3
    };

    // --- Low-level write helpers --------------------------------------------
    // Raw in-memory representation, no endianness conversion. This project
    // targets x86-64 Linux (WSL2) only -- see project dev-environment notes
    // -- so byte-order portability is not a real constraint here. Flagged
    // as a deliberate assumption, not an oversight.

    void write_bytes(FILE *f, const void *data, size_t len)
    {
        if (len > 0 && std::fwrite(data, 1, len, f) != len)
        {
            std::fprintf(stderr, "FATAL: short write while saving RDB file\n");
            std::exit(1);
        }
    }

    void write_u8(FILE *f, uint8_t v) { write_bytes(f, &v, sizeof(v)); }
    void write_u32(FILE *f, uint32_t v) { write_bytes(f, &v, sizeof(v)); }
    void write_u64(FILE *f, uint64_t v) { write_bytes(f, &v, sizeof(v)); }

    void write_string(FILE *f, const std::string &s)
    {
        write_u32(f, static_cast<uint32_t>(s.size()));
        write_bytes(f, s.data(), s.size());
    }

    // 0 = no TTL. Otherwise an absolute wall-clock millisecond timestamp,
    // same convention as AOF's PEXPIREAT entries -- converted from the
    // store's steady_clock expires_at by computing the remaining duration
    // right now and adding it to wall_clock_now_ms(). steady_clock alone
    // can't be written directly: it has no defined relationship to
    // wall-clock time across a process restart (see string_store.h's own
    // comment on this).
    uint64_t expires_at_to_wire(const std::optional<std::chrono::steady_clock::time_point> &expires_at)
    {
        if (!expires_at.has_value())
        {
            return 0;
        }
        auto remaining = *expires_at - std::chrono::steady_clock::now();
        long long remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
        long long abs_ms = wall_clock_now_ms() + remaining_ms;
        // A key already expired (or expiring in the past) at save time
        // still gets a valid, merely-past, timestamp written. Load
        // reconstructs a time_point already in the past, which every
        // store's existing lazy-eviction logic (find_valid) already
        // handles correctly -- same as PEXPIREAT with a past timestamp
        // today. Not special-cased here.
        return static_cast<uint64_t>(abs_ms);
    }

    std::optional<std::chrono::steady_clock::time_point> wire_to_expires_at(uint64_t abs_ms)
    {
        if (abs_ms == 0)
        {
            return std::nullopt;
        }
        long long remaining_ms = static_cast<long long>(abs_ms) - wall_clock_now_ms();
        return std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining_ms);
    }

    // --- Low-level read helpers ----------------------------------------------

    void read_bytes(FILE *f, void *out, size_t len)
    {
        if (len > 0 && std::fread(out, 1, len, f) != len)
        {
            std::fprintf(stderr, "FATAL: '%s' is truncated or corrupted (short read)\n", kRdbPath);
            std::exit(1);
        }
    }

    uint32_t read_u32(FILE *f)
    {
        uint32_t v;
        read_bytes(f, &v, sizeof(v));
        return v;
    }

    uint64_t read_u64(FILE *f)
    {
        uint64_t v;
        read_bytes(f, &v, sizeof(v));
        return v;
    }

    std::string read_string(FILE *f)
    {
        uint32_t len = read_u32(f);
        std::string s(len, '\0');
        read_bytes(f, s.data(), len);
        return s;
    }

} // namespace

void rdb_save()
{
    FILE *f = std::fopen(kRdbTmpPath, "wb");
    if (f == nullptr)
    {
        std::fprintf(stderr, "FATAL: could not open '%s' for writing RDB snapshot\n", kRdbTmpPath);
        std::exit(1);
    }

    write_bytes(f, kMagic, sizeof(kMagic));

    g_string_store.for_each([f](const std::string &key, const ValueEntry &entry)
                            {
        write_u8(f, static_cast<uint8_t>(RdbType::String));
        write_string(f, key);
        write_u64(f, expires_at_to_wire(entry.expires_at));
        write_string(f, entry.value); });

    g_hash_store.for_each([f](const std::string &key, const HashEntry &entry)
                          {
        write_u8(f, static_cast<uint8_t>(RdbType::Hash));
        write_string(f, key);
        write_u64(f, expires_at_to_wire(entry.expires_at));
        write_u32(f, static_cast<uint32_t>(entry.fields.size()));
        for (const auto &kv : entry.fields)
        {
            write_string(f, kv.first);
            write_string(f, kv.second);
        } });

    g_list_store.for_each([f](const std::string &key, const ListEntry &entry)
                          {
        write_u8(f, static_cast<uint8_t>(RdbType::List));
        write_string(f, key);
        write_u64(f, expires_at_to_wire(entry.expires_at));
        write_u32(f, static_cast<uint32_t>(entry.items.size()));
        for (const auto &item : entry.items)
        {
            write_string(f, item);
        } });

    g_zset_store.for_each([f](const std::string &key, const ZsetStore::ZsetEntry &entry)
                          {
        write_u8(f, static_cast<uint8_t>(RdbType::Zset));
        write_string(f, key);
        write_u64(f, expires_at_to_wire(entry.expires_at));
        write_u32(f, static_cast<uint32_t>(entry.scores.size()));
        for (const auto &kv : entry.scores)
        {
            write_string(f, kv.first);
            double score = kv.second;
            write_bytes(f, &score, sizeof(score));
        } });

    if (std::fflush(f) != 0 || fsync(fileno(f)) != 0)
    {
        std::fprintf(stderr, "FATAL: fsync failed while saving RDB file\n");
        std::exit(1);
    }
    std::fclose(f);

    if (std::rename(kRdbTmpPath, kRdbPath) != 0)
    {
        std::fprintf(stderr, "FATAL: could not rename '%s' to '%s'\n", kRdbTmpPath, kRdbPath);
        std::exit(1);
    }
}

void rdb_load()
{
    FILE *f = std::fopen(kRdbPath, "rb");
    if (f == nullptr)
    {
        // No RDB file yet -- fresh server, nothing to load.
        return;
    }

    g_loading_rdb = true;

    char magic[sizeof(kMagic)];
    read_bytes(f, magic, sizeof(magic));
    if (std::memcmp(magic, kMagic, sizeof(kMagic)) != 0)
    {
        std::fprintf(stderr, "FATAL: '%s' has an invalid RDB magic header\n", kRdbPath);
        std::exit(1);
    }

    while (true)
    {
        uint8_t tag_byte = 0;
        size_t n = std::fread(&tag_byte, 1, 1, f);
        if (n == 0)
        {
            break; // clean EOF between records -- matches aof_replay()'s
                   // "empty read = done" treatment, not an error.
        }

        std::string key = read_string(f);
        uint64_t expires_wire = read_u64(f);
        auto expires_at = wire_to_expires_at(expires_wire);

        switch (static_cast<RdbType>(tag_byte))
        {
        case RdbType::String:
        {
            std::string value = read_string(f);
            g_string_store.load_raw(key, value, expires_at);
            break;
        }
        case RdbType::Hash:
        {
            uint32_t count = read_u32(f);
            std::unordered_map<std::string, std::string> fields_map;
            fields_map.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
            {
                std::string field = read_string(f);
                std::string value = read_string(f);
                fields_map.emplace(std::move(field), std::move(value));
            }
            g_hash_store.load_raw(key, fields_map, expires_at);
            break;
        }
        case RdbType::List:
        {
            uint32_t count = read_u32(f);
            std::deque<std::string> items_deque;
            for (uint32_t i = 0; i < count; ++i)
            {
                items_deque.push_back(read_string(f));
            }
            g_list_store.load_raw(key, items_deque, expires_at);
            break;
        }
        case RdbType::Zset:
        {
            uint32_t count = read_u32(f);
            std::vector<std::pair<double, std::string>> pairs;
            pairs.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
            {
                std::string member = read_string(f);
                double score = 0.0;
                read_bytes(f, &score, sizeof(score));
                pairs.emplace_back(score, std::move(member));
            }
            g_zset_store.load_raw(key, pairs, expires_at);
            break;
        }
        default:
            std::fprintf(stderr, "FATAL: '%s' has an unrecognized type tag (%d)\n",
                         kRdbPath, static_cast<int>(tag_byte));
            std::exit(1);
        }
    }

    std::fclose(f);
    g_loading_rdb = false;
}