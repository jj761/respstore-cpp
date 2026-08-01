#include "datastore/zset_store.h"

#include <cstdio>
#include <string>

namespace
{

    int g_total = 0;
    int g_passed = 0;

    void check(bool condition, const std::string &test_name)
    {
        ++g_total;
        if (condition)
        {
            ++g_passed;
            std::printf("[PASS] %s\n", test_name.c_str());
        }
        else
        {
            std::printf("[FAIL] %s\n", test_name.c_str());
        }
    }

    void test_exists()
    {
        ZsetStore store;
        check(store.exists("nosuchkey") == false, "exists() on a never-created key returns false");

        store.zadd("z1", {{1.0, "a"}});
        check(store.exists("z1") == true, "exists() on a key with at least one member returns true");
    }

    void test_del()
    {
        ZsetStore store;
        check(store.del("nosuchkey") == false, "del() on a never-created key returns false");

        store.zadd("z1", {{1.0, "a"}});
        check(store.del("z1") == true, "del() on an existing key returns true");
        check(store.exists("z1") == false, "key is gone from exists() after del()");
        check(store.del("z1") == false, "del() on an already-deleted key returns false, not an error");
    }

    void test_ttl_on_key_states()
    {
        ZsetStore store;
        check(store.ttl("nosuchkey") == -2, "ttl() on a never-created key returns -2");

        store.zadd("z1", {{1.0, "a"}});
        check(store.ttl("z1") == -1, "ttl() on an existing key with no TTL set returns -1");
    }

    void test_expire_basic()
    {
        ZsetStore store;
        check(store.expire("nosuchkey", 100) == false, "expire() on a never-created key returns false");

        store.zadd("z1", {{1.0, "a"}});
        check(store.expire("z1", 100) == true, "expire() on an existing key returns true");

        long long t = store.ttl("z1");
        check(t >= 99 && t <= 100, "ttl() shortly after expire(key, 100) is 99 or 100 (truncation-tolerant)");
    }

    void test_expire_zero_is_immediate_expiry()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 0);

        check(store.exists("z1") == false, "expire(key, 0) makes the key immediately absent via exists()");
        check(store.ttl("z1") == -2, "ttl() on a key expired via expire(key, 0) reports -2, same as never-created");
    }

    void test_zadd_onto_existing_key_preserves_ttl()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 100);

        long long added = store.zadd("z1", {{2.0, "b"}});
        check(added == 1, "sanity: zadd onto an existing key returns count of new members");

        long long t = store.ttl("z1");
        check(t >= 99 && t <= 100, "zadd onto an existing, TTL'd key does not reset the key's TTL");
    }

    void test_zincrby_onto_existing_key_preserves_ttl()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 100);

        store.zincrby("z1", 5.0, "a");
        long long t = store.ttl("z1");
        check(t >= 99 && t <= 100, "zincrby onto an existing, TTL'd key does not reset the key's TTL");
    }

    void test_zadd_brand_new_key_has_no_ttl()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}}); // brand new key, no prior expire() call
        check(store.ttl("z1") == -1, "zadd() creating a brand new key leaves it with no TTL");
    }

    void test_zincrby_brand_new_key_has_no_ttl()
    {
        ZsetStore store;
        store.zincrby("z1", 5.0, "a"); // brand new key, no prior expire() call
        check(store.ttl("z1") == -1, "zincrby() creating a brand new key leaves it with no TTL");
    }

    void test_zadd_onto_expired_key_starts_fresh_without_ttl()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 0); // immediately expired

        store.zadd("z1", {{2.0, "b"}}); // adds onto what is now an expired-and-evicted key
        check(store.ttl("z1") == -1, "zadd onto an expired key starts a fresh entry with no TTL");

        auto members = store.zrange("z1", 0, -1);
        check(members.size() == 1 && members[0].first == "b",
              "the fresh entry after an expired zadd only contains the new member, not the old one");
    }

    void test_del_removes_even_with_ttl_set()
    {
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 100);
        check(store.del("z1") == true, "del() on a key with an active TTL returns true");
        check(store.exists("z1") == false, "key with an active TTL is fully gone after del()");
    }

    void test_zrem_last_member_via_expired_relookup()
    {
        // Regression guard: zrem's internal find_valid must still correctly
        // erase the key on its own (non-expiry) empty-key path, not be
        // confused by the new expiry machinery.
        ZsetStore store;
        store.zadd("z1", {{1.0, "a"}});
        store.expire("z1", 100);
        check(store.zrem("z1", {"a"}) == 1, "zrem removing the only member of a TTL'd key returns 1");
        check(store.exists("z1") == false, "key is gone after zrem empties it, even though it had an active TTL");
        check(store.ttl("z1") == -2, "ttl() on a key erased by zrem (not by expiry) reports -2");
    }

} // namespace

int main()
{
    test_exists();
    test_del();
    test_ttl_on_key_states();
    test_expire_basic();
    test_expire_zero_is_immediate_expiry();
    test_zadd_onto_existing_key_preserves_ttl();
    test_zincrby_onto_existing_key_preserves_ttl();
    test_zadd_brand_new_key_has_no_ttl();
    test_zincrby_brand_new_key_has_no_ttl();
    test_zadd_onto_expired_key_starts_fresh_without_ttl();
    test_del_removes_even_with_ttl_set();
    test_zrem_last_member_via_expired_relookup();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}