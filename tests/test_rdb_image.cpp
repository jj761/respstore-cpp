// The snapshot a leader sends to a replica is built in memory
// (rdb_serialize) while SAVE writes it to a file (rdb_save). Both go through
// the same encoder and must produce the same bytes, and an image must load
// back into the same dataset, TTLs included.
//
// Byte identity is checked on data without TTLs. A TTL is held in memory as
// a steady-clock deadline and converted to an absolute wall-clock time at
// the moment of serialization, so two snapshots taken a few milliseconds
// apart legitimately differ in those 8 bytes (and in the CRC). With TTLs the
// test checks instead that both decode to the same deadlines.

#include "test_util.h"
#include "../src/command_dispatch.h"
#include "../src/datastore/expiry.h"
#include "../src/rdb.h"

#include <cstdlib>
#include <unistd.h>

using namespace test_util;

namespace
{
    const std::string kBinary("bin\0ary", 7);

    void populate_plain()
    {
        g_string_store.set("s1", "plain", std::nullopt);
        g_string_store.set("s2", kBinary, std::nullopt);
        g_hash_store.hset("h1", "f1", "v1");
        g_hash_store.hset("h1", "f2", "");
        g_list_store.rpush("l1", {"a", "b", "c"});
        g_zset_store.zadd("z1", {{1.5, "m1"}, {-2, "m2"}, {0, "m3"}});
    }

    void add_ttls()
    {
        g_string_store.set("s2", kBinary, expiry::deadline_after_ms(100000));
        g_hash_store.expire("h1", 500);
        g_zset_store.expire("z1", 1000);
    }

    std::optional<std::string> get_str(const std::string &k)
    {
        std::string v;
        if (!g_string_store.get(k, v))
            return std::nullopt;
        return v;
    }

    std::optional<std::string> hget(const std::string &k, const std::string &f)
    {
        std::string v;
        if (!g_hash_store.hget(k, f, v))
            return std::nullopt;
        return v;
    }

    void clear_all()
    {
        g_string_store.clear();
        g_hash_store.clear();
        g_list_store.clear();
        g_zset_store.clear();
    }
} // namespace

int main()
{
    TempDir dir;
    if (::chdir(dir.path().c_str()) != 0)
        return 1;

    // 1. Same encoder, same bytes.
    populate_plain();
    std::string err;
    check(rdb_save(42, err), "rdb_save succeeds (" + err + ")");
    check(read_file(kRdbPath) == rdb_serialize(42), "in-memory image is byte-identical to the file (no TTLs)");

    // 2. With TTLs: same length, and both decode to the same deadlines.
    add_ttls();
    check(rdb_save(42, err), "rdb_save with TTLs succeeds");
    std::string file = read_file(kRdbPath);
    std::string image = rdb_serialize(42);
    check(file.size() == image.size(), "with TTLs: file and image have the same length");
    clear_all();
    check(rdb_load().ok, "file with TTLs loads");
    long long file_pttl = g_string_store.pttl("s2");

    // 3. The image loads back into the same dataset.
    clear_all();
    RdbLoadResult r = rdb_load_from_memory(image);
    check(r.ok, "image loads (" + r.error + ")");
    check(r.covered_seq == 42, "covered_seq survives");
    check(r.keys == 5, "5 keys loaded");
    check(get_str("s1") == std::optional<std::string>("plain"), "string without TTL");
    check(get_str("s2") == std::optional<std::string>(kBinary), "binary-safe string value");
    long long ttl = g_string_store.ttl("s2");
    check(ttl >= 99 && ttl <= 100, "string TTL round-trips (" + std::to_string(ttl) + ")");
    long long image_pttl = g_string_store.pttl("s2");
    check(std::llabs(file_pttl - image_pttl) <= 50, "file and image decode to the same deadline (" +
                                                       std::to_string(file_pttl) + " vs " +
                                                       std::to_string(image_pttl) + " ms)");
    check(g_string_store.ttl("s1") == -1, "no TTL stays no TTL");
    check(hget("h1", "f2") == std::optional<std::string>(""), "hash with an empty value");
    check(g_hash_store.ttl("h1") >= 499, "hash TTL round-trips");
    check(g_list_store.lrange("l1", 0, -1) == std::vector<std::string>({"a", "b", "c"}), "list order kept");
    check(g_zset_store.zscore("z1", "m2") == std::optional<double>(-2), "zset score kept");
    check(g_zset_store.ttl("z1") >= 999, "zset TTL round-trips");

    // 4. A damaged image is rejected before anything is loaded.
    clear_all();
    std::string bad = image;
    bad[bad.size() / 2] ^= 0x01;
    RdbLoadResult rb = rdb_load_from_memory(bad);
    check(!rb.ok, "a flipped bit is rejected (" + rb.error + ")");
    check(g_string_store.size() == 0 && g_list_store.size() == 0, "nothing loaded from a damaged image");

    return test_summary();
}
