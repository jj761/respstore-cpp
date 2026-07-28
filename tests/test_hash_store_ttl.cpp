#include "datastore/hash_store.h"

#include <cstdio>
#include <string>
#include <thread>
#include <chrono>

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
        HashStore store;
        check(store.exists("nosuchkey") == false, "exists() on a never-created key returns false");

        store.hset("h1", "f1", "v1");
        check(store.exists("h1") == true, "exists() on a key with at least one field returns true");
    }

    void test_del()
    {
        HashStore store;
        check(store.del("nosuchkey") == false, "del() on a never-created key returns false");

        store.hset("h1", "f1", "v1");
        check(store.del("h1") == true, "del() on an existing key returns true");
        check(store.exists("h1") == false, "key is gone from exists() after del()");
        check(store.del("h1") == false, "del() on an already-deleted key returns false, not an error");
    }

    void test_ttl_on_key_states()
    {
        HashStore store;
        check(store.ttl("nosuchkey") == -2, "ttl() on a never-created key returns -2");

        store.hset("h1", "f1", "v1");
        check(store.ttl("h1") == -1, "ttl() on an existing key with no TTL set returns -1");
    }

    void test_expire_basic()
    {
        HashStore store;
        check(store.expire("nosuchkey", 100) == false, "expire() on a never-created key returns false");

        store.hset("h1", "f1", "v1");
        check(store.expire("h1", 100) == true, "expire() on an existing key returns true");

        long long t = store.ttl("h1");
        check(t >= 99 && t <= 100, "ttl() shortly after expire(key, 100) is 99 or 100 (truncation-tolerant)");
    }

    void test_expire_zero_is_immediate_expiry()
    {
        HashStore store;
        store.hset("h1", "f1", "v1");
        store.expire("h1", 0);

        check(store.exists("h1") == false, "expire(key, 0) makes the key immediately absent via exists()");
        check(store.ttl("h1") == -2, "ttl() on a key expired via expire(key, 0) reports -2, same as never-created");
    }

    void test_hset_overwrite_preserves_ttl()
    {
        HashStore store;
        store.hset("h1", "f1", "v1");
        store.expire("h1", 100);

        std::string out;
        store.hget("h1", "f1", out);
        check(out == "v1", "sanity: field f1 reads back v1 before the overwrite");

        store.hset("h1", "f1", "v2"); // overwrite existing field
        long long t = store.ttl("h1");
        check(t >= 99 && t <= 100, "overwriting an existing field via hset() does not reset the key's TTL");
    }

    void test_hset_new_field_preserves_ttl()
    {
        HashStore store;
        store.hset("h1", "f1", "v1");
        store.expire("h1", 100);

        store.hset("h1", "f2", "v2"); // brand new field, existing key
        long long t = store.ttl("h1");
        check(t >= 99 && t <= 100, "adding a new field to an existing key via hset() does not reset the key's TTL");
    }

    void test_hset_brand_new_key_has_no_ttl()
    {
        HashStore store;
        store.hset("h1", "f1", "v1"); // brand new key, no prior expire() call
        check(store.ttl("h1") == -1, "hset() creating a brand new key leaves it with no TTL");
    }

    void test_del_removes_even_with_ttl_set()
    {
        HashStore store;
        store.hset("h1", "f1", "v1");
        store.expire("h1", 100);
        check(store.del("h1") == true, "del() on a key with an active TTL returns true");
        check(store.exists("h1") == false, "key with an active TTL is fully gone after del()");
    }

} // namespace

int main()
{
    test_exists();
    test_del();
    test_ttl_on_key_states();
    test_expire_basic();
    test_expire_zero_is_immediate_expiry();
    test_hset_overwrite_preserves_ttl();
    test_hset_new_field_preserves_ttl();
    test_hset_brand_new_key_has_no_ttl();
    test_del_removes_even_with_ttl_set();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}