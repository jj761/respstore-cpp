#include "rdb.h"
#include "aof.h"
#include "command_dispatch.h"
#include "datastore/string_store.h"
#include "datastore/hash_store.h"
#include "datastore/list_store.h"
#include "datastore/zset_store.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

const char *const kRdbPath = "respstore.rdb";

namespace
{
    const char kMagicV1[8] = {'R', 'E', 'S', 'P', 'R', 'D', 'B', '1'};
    const char kMagicV2[8] = {'R', 'E', 'S', 'P', 'R', 'D', 'B', '2'};
    constexpr uint8_t kEndMarker = 0xFF;

    enum class RdbType : uint8_t
    {
        String = 0,
        Hash = 1,
        List = 2,
        Zset = 3
    };

    // --- CRC32 (IEEE 802.3, reflected, poly 0xEDB88320) ----------------------

    const std::array<uint32_t, 256> &crc_table()
    {
        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> t{};
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                t[i] = c;
            }
            return t;
        }();
        return table;
    }

    // Running CRC: pass the previous return value back in (start with 0).
    uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
    {
        const auto &t = crc_table();
        const unsigned char *p = static_cast<const unsigned char *>(data);
        crc = ~crc;
        for (size_t i = 0; i < len; ++i)
            crc = t[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
        return ~crc;
    }

    // --- Writer: one code path for both the file and the in-memory image -----

    class RdbWriter
    {
    public:
        explicit RdbWriter(FILE *f) : f_(f) {}
        explicit RdbWriter(std::string *out) : out_(out) {}

        void bytes(const void *data, size_t len)
        {
            if (len == 0)
                return;
            crc_ = crc32_update(crc_, data, len);
            if (out_ != nullptr)
                out_->append(static_cast<const char *>(data), len);
            else if (ok_ && std::fwrite(data, 1, len, f_) != len)
                ok_ = false;
        }
        void u8(uint8_t v) { bytes(&v, sizeof(v)); }
        void u32(uint32_t v) { bytes(&v, sizeof(v)); }
        void u64(uint64_t v) { bytes(&v, sizeof(v)); }
        void str(const std::string &s)
        {
            u32(static_cast<uint32_t>(s.size()));
            bytes(s.data(), s.size());
        }
        uint32_t crc() const { return crc_; }
        bool ok() const { return ok_; }

    private:
        FILE *f_ = nullptr;
        std::string *out_ = nullptr;
        uint32_t crc_ = 0;
        bool ok_ = true;
    };

    // 0 = no TTL. Otherwise an absolute wall-clock millisecond timestamp,
    // same convention as AOF's PEXPIREAT entries -- converted from the
    // store's steady_clock expires_at by computing the remaining duration
    // right now and adding it to wall_clock_now_ms(). steady_clock alone
    // can't be written directly: it has no defined relationship to
    // wall-clock time across a process restart.
    uint64_t expires_at_to_wire(const std::optional<std::chrono::steady_clock::time_point> &expires_at)
    {
        if (!expires_at.has_value())
        {
            return 0;
        }
        auto remaining = *expires_at - std::chrono::steady_clock::now();
        long long remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
        long long abs_ms = wall_clock_now_ms() + remaining_ms;
        // for_each() already skips expired keys, so this only matters for a
        // key that expires in the instant between that check and this one.
        // Writing at least 1 keeps it from being confused with "no TTL";
        // the loader then sees a past deadline and the key lazily expires.
        return abs_ms > 0 ? static_cast<uint64_t>(abs_ms) : 1;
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

    void write_snapshot(RdbWriter &w, uint64_t covered_seq)
    {
        w.bytes(kMagicV2, sizeof(kMagicV2));
        w.u64(covered_seq);

        g_string_store.for_each([&w](const std::string &key, const ValueEntry &entry)
                                {
            w.u8(static_cast<uint8_t>(RdbType::String));
            w.str(key);
            w.u64(expires_at_to_wire(entry.expires_at));
            w.str(entry.value); });

        g_hash_store.for_each([&w](const std::string &key, const HashEntry &entry)
                              {
            w.u8(static_cast<uint8_t>(RdbType::Hash));
            w.str(key);
            w.u64(expires_at_to_wire(entry.expires_at));
            w.u32(static_cast<uint32_t>(entry.fields.size()));
            for (const auto &kv : entry.fields)
            {
                w.str(kv.first);
                w.str(kv.second);
            } });

        g_list_store.for_each([&w](const std::string &key, const ListEntry &entry)
                              {
            w.u8(static_cast<uint8_t>(RdbType::List));
            w.str(key);
            w.u64(expires_at_to_wire(entry.expires_at));
            w.u32(static_cast<uint32_t>(entry.items.size()));
            for (const auto &item : entry.items)
            {
                w.str(item);
            } });

        g_zset_store.for_each([&w](const std::string &key, const ZsetStore::ZsetEntry &entry)
                              {
            w.u8(static_cast<uint8_t>(RdbType::Zset));
            w.str(key);
            w.u64(expires_at_to_wire(entry.expires_at));
            w.u32(static_cast<uint32_t>(entry.scores.size()));
            for (const auto &kv : entry.scores)
            {
                w.str(kv.first);
                double score = kv.second;
                w.bytes(&score, sizeof(score));
            } });

        w.u8(kEndMarker);
        uint32_t crc = w.crc();
        w.bytes(&crc, sizeof(crc)); // the CRC itself is not part of the CRC
    }

    // --- Reader: bounds-checked, over either a FILE or a memory buffer --------

    class RdbReader
    {
    public:
        RdbReader(FILE *f, uint64_t size) : f_(f), remaining_(size) {}
        RdbReader(const std::string &image, uint64_t limit) : mem_(&image), remaining_(limit) {}

        uint64_t remaining() const { return remaining_; }

        bool bytes(void *out, size_t len)
        {
            if (len > remaining_)
                return false;
            if (len == 0)
                return true;
            if (mem_ != nullptr)
            {
                std::memcpy(out, mem_->data() + pos_, len);
                pos_ += len;
            }
            else if (std::fread(out, 1, len, f_) != len)
            {
                return false;
            }
            remaining_ -= len;
            return true;
        }
        bool u8(uint8_t &v) { return bytes(&v, sizeof(v)); }
        bool u32(uint32_t &v) { return bytes(&v, sizeof(v)); }
        bool u64(uint64_t &v) { return bytes(&v, sizeof(v)); }

        // Never allocates more than the bytes actually left in the input,
        // so a corrupt length field cannot request a 4 GiB buffer (F18).
        bool str(std::string &s)
        {
            uint32_t len = 0;
            if (!u32(len) || len > remaining_)
                return false;
            s.assign(len, '\0');
            return bytes(s.data(), len);
        }

    private:
        FILE *f_ = nullptr;
        const std::string *mem_ = nullptr;
        size_t pos_ = 0;
        uint64_t remaining_ = 0;
    };

    // Parses records until the end marker (v2) or end of input (v1),
    // calling each store's load_raw. The CRC has already been verified for
    // v2 by the caller, so this only has to catch structural problems.
    bool read_records(RdbReader &r, int version, RdbLoadResult &res)
    {
        auto fail = [&res](const std::string &why)
        {
            res.ok = false;
            res.error = why;
            return false;
        };

        while (true)
        {
            if (version == 1 && r.remaining() == 0)
                return true;
            uint8_t tag = 0;
            if (!r.u8(tag))
                return fail("snapshot is truncated (missing end marker)");
            if (version == 2 && tag == kEndMarker)
                return true;

            std::string key;
            uint64_t expires_wire = 0;
            if (!r.str(key) || !r.u64(expires_wire))
                return fail("snapshot is truncated inside a key header");
            auto expires_at = wire_to_expires_at(expires_wire);

            switch (static_cast<RdbType>(tag))
            {
            case RdbType::String:
            {
                std::string value;
                if (!r.str(value))
                    return fail("snapshot is truncated inside string '" + key + "'");
                g_string_store.load_raw(key, value, expires_at);
                break;
            }
            case RdbType::Hash:
            {
                uint32_t count = 0;
                // Every field needs at least two 4-byte length prefixes.
                if (!r.u32(count) || static_cast<uint64_t>(count) * 8 > r.remaining())
                    return fail("snapshot has an impossible field count for hash '" + key + "'");
                std::unordered_map<std::string, std::string> fields_map;
                fields_map.reserve(count);
                for (uint32_t i = 0; i < count; ++i)
                {
                    std::string field, value;
                    if (!r.str(field) || !r.str(value))
                        return fail("snapshot is truncated inside hash '" + key + "'");
                    fields_map.emplace(std::move(field), std::move(value));
                }
                g_hash_store.load_raw(key, fields_map, expires_at);
                break;
            }
            case RdbType::List:
            {
                uint32_t count = 0;
                if (!r.u32(count) || static_cast<uint64_t>(count) * 4 > r.remaining())
                    return fail("snapshot has an impossible item count for list '" + key + "'");
                std::deque<std::string> items;
                for (uint32_t i = 0; i < count; ++i)
                {
                    std::string item;
                    if (!r.str(item))
                        return fail("snapshot is truncated inside list '" + key + "'");
                    items.push_back(std::move(item));
                }
                g_list_store.load_raw(key, items, expires_at);
                break;
            }
            case RdbType::Zset:
            {
                uint32_t count = 0;
                if (!r.u32(count) || static_cast<uint64_t>(count) * 12 > r.remaining())
                    return fail("snapshot has an impossible member count for zset '" + key + "'");
                std::vector<std::pair<double, std::string>> pairs;
                pairs.reserve(count);
                for (uint32_t i = 0; i < count; ++i)
                {
                    std::string member;
                    double score = 0.0;
                    if (!r.str(member) || !r.bytes(&score, sizeof(score)))
                        return fail("snapshot is truncated inside zset '" + key + "'");
                    if (std::isnan(score))
                        return fail("snapshot has a NaN score in zset '" + key + "'");
                    pairs.emplace_back(score, std::move(member));
                }
                g_zset_store.load_raw(key, pairs, expires_at);
                break;
            }
            default:
                return fail("snapshot has an unknown record type " + std::to_string(static_cast<int>(tag)));
            }
            ++res.keys;
        }
    }

    // Reads the 8-byte magic and (v2) the covered_seq header.
    bool read_header(RdbReader &r, RdbLoadResult &res)
    {
        char magic[8];
        if (!r.bytes(magic, sizeof(magic)))
        {
            res.ok = false;
            res.error = "snapshot is too short to contain a header";
            return false;
        }
        if (std::memcmp(magic, kMagicV2, sizeof(magic)) == 0)
        {
            res.version = 2;
            if (!r.u64(res.covered_seq))
            {
                res.ok = false;
                res.error = "snapshot is truncated inside its header";
                return false;
            }
            return true;
        }
        if (std::memcmp(magic, kMagicV1, sizeof(magic)) == 0)
        {
            res.version = 1;
            res.covered_seq = 0;
            return true;
        }
        res.ok = false;
        res.error = "not a respstore snapshot (bad magic header)";
        return false;
    }

    std::string temp_path()
    {
        return std::string(kRdbPath) + ".tmp." + std::to_string(getpid());
    }
} // namespace

bool rdb_save(uint64_t covered_seq, std::string &err)
{
    std::string tmp = temp_path();
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (f == nullptr)
    {
        err = "could not open '" + tmp + "' for writing: " + std::strerror(errno);
        return false;
    }

    RdbWriter w(f);
    write_snapshot(w, covered_seq);

    bool ok = w.ok() && std::fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (std::fclose(f) != 0)
        ok = false;
    if (!ok)
    {
        err = "error writing snapshot to '" + tmp + "': " + std::strerror(errno);
        std::remove(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), kRdbPath) != 0)
    {
        err = "could not rename '" + tmp + "' to '" + kRdbPath + "': " + std::strerror(errno);
        std::remove(tmp.c_str());
        return false;
    }
    // Without this the rename itself may not survive a power loss (F17).
    fsync_directory(".");
    return true;
}

std::string rdb_serialize(uint64_t covered_seq)
{
    std::string out;
    RdbWriter w(&out);
    write_snapshot(w, covered_seq);
    return out;
}

RdbLoadResult rdb_load()
{
    RdbLoadResult res;
    FILE *f = std::fopen(kRdbPath, "rb");
    if (f == nullptr)
    {
        if (errno != ENOENT)
        {
            res.ok = false;
            res.error = std::string("could not open '") + kRdbPath + "': " + std::strerror(errno);
        }
        return res; // no snapshot yet: fresh server
    }
    res.present = true;

    struct stat st;
    if (fstat(fileno(f), &st) != 0)
    {
        std::fclose(f);
        res.ok = false;
        res.error = "could not stat snapshot";
        return res;
    }
    uint64_t size = static_cast<uint64_t>(st.st_size);

    // Pass 1 (v2 only): verify the CRC over the whole file before loading a
    // single key, so a corrupt snapshot is rejected without side effects.
    char magic[8] = {};
    bool is_v2 = size >= sizeof(magic) && std::fread(magic, 1, sizeof(magic), f) == sizeof(magic) &&
                 std::memcmp(magic, kMagicV2, sizeof(magic)) == 0;
    if (is_v2)
    {
        if (size < sizeof(kMagicV2) + 8 + 1 + 4)
        {
            std::fclose(f);
            res.ok = false;
            res.error = "snapshot is truncated (shorter than an empty snapshot)";
            return res;
        }
        uint32_t crc = crc32_update(0, magic, sizeof(magic));
        uint64_t body = size - 4 - sizeof(magic);
        std::vector<char> buf(1 << 16);
        while (body > 0)
        {
            size_t take = static_cast<size_t>(std::min<uint64_t>(body, buf.size()));
            if (std::fread(buf.data(), 1, take, f) != take)
                break;
            crc = crc32_update(crc, buf.data(), take);
            body -= take;
        }
        uint32_t stored = 0;
        if (body != 0 || std::fread(&stored, 1, sizeof(stored), f) != sizeof(stored) || stored != crc)
        {
            std::fclose(f);
            res.ok = false;
            res.error = "snapshot checksum mismatch (the file is corrupted or truncated)";
            return res;
        }
    }

    // Pass 2: parse and load.
    std::rewind(f);
    RdbReader r(f, is_v2 ? size - 4 : size);
    if (read_header(r, res))
        read_records(r, res.version, res);
    std::fclose(f);
    return res;
}

RdbLoadResult rdb_load_from_memory(const std::string &image)
{
    RdbLoadResult res;
    res.present = true;
    if (image.size() < sizeof(kMagicV2) + 8 + 1 + 4 || std::memcmp(image.data(), kMagicV2, 8) != 0)
    {
        res.ok = false;
        res.error = "snapshot image is too short or not version 2";
        return res;
    }
    uint32_t stored = 0;
    std::memcpy(&stored, image.data() + image.size() - 4, 4);
    if (crc32_update(0, image.data(), image.size() - 4) != stored)
    {
        res.ok = false;
        res.error = "snapshot image checksum mismatch";
        return res;
    }
    RdbReader r(image, image.size() - 4); // stop before the CRC
    if (read_header(r, res))
        read_records(r, res.version, res);
    return res;
}
