#include "datastore/list_store.h"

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
        ListStore store;
        check(store.exists("nosuchkey") == false, "exists() on a never-created key returns false");

        store.rpush("l1", {"a"});
        check(store.exists("l1") == true, "exists() on a key with at least one element returns true");
    }

    void test_del()
    {
        ListStore store;
        check(store.del("nosuchkey") == false, "del() on a never-created key returns false");

        store.rpush("l1", {"a"});
        check(store.del("l1") == true, "del() on an existing key returns true");
        check(store.exists("l1") == false, "key is gone from exists() after del()");
        check(store.del("l1") == false, "del() on an already-deleted key returns false, not an error");
    }

    void test_ttl_on_key_states()
    {
        ListStore store;
        check(store.ttl("nosuchkey") == -2, "ttl() on a never-created key returns -2");

        store.rpush("l1", {"a"});
        check(store.ttl("l1") == -1, "ttl() on an existing key with no TTL set returns -1");
    }

    void test_expire_basic()
    {
        ListStore store;
        check(store.expire("nosuchkey", 100) == false, "expire() on a never-created key returns false");

        store.rpush("l1", {"a"});
        check(store.expire("l1", 100) == true, "expire() on an existing key returns true");

        long long t = store.ttl("l1");
        check(t >= 99 && t <= 100, "ttl() shortly after expire(key, 100) is 99 or 100 (truncation-tolerant)");
    }

    void test_expire_zero_is_immediate_expiry()
    {
        ListStore store;
        store.rpush("l1", {"a"});
        store.expire("l1", 0);

        check(store.exists("l1") == false, "expire(key, 0) makes the key immediately absent via exists()");
        check(store.ttl("l1") == -2, "ttl() on a key expired via expire(key, 0) reports -2, same as never-created");
    }

    void test_rpush_onto_existing_key_preserves_ttl()
    {
        ListStore store;
        store.rpush("l1", {"a"});
        store.expire("l1", 100);

        long long len = store.rpush("l1", {"b"});
        check(len == 2, "sanity: rpush onto an existing key returns the new length");

        long long t = store.ttl("l1");
        check(t >= 99 && t <= 100, "rpush onto an existing, TTL'd key does not reset the key's TTL");
    }

    void test_lpush_onto_existing_key_preserves_ttl()
    {
        ListStore store;
        store.rpush("l1", {"a"});
        store.expire("l1", 100);

        long long len = store.lpush("l1", {"b"});
        check(len == 2, "sanity: lpush onto an existing key returns the new length");

        long long t = store.ttl("l1");
        check(t >= 99 && t <= 100, "lpush onto an existing, TTL'd key does not reset the key's TTL");
    }

    void test_rpush_brand_new_key_has_no_ttl()
    {
        ListStore store;
        store.rpush("l1", {"a"}); // brand new key, no prior expire() call
        check(store.ttl("l1") == -1, "rpush() creating a brand new key leaves it with no TTL");
    }

    void test_lpush_brand_new_key_has_no_ttl()
    {
        ListStore store;
        store.lpush("l1", {"a"}); // brand new key, no prior expire() call
        check(store.ttl("l1") == -1, "lpush() creating a brand new key leaves it with no TTL");
    }

    void test_push_onto_expired_key_starts_fresh_without_ttl()
    {
        ListStore store;
        store.rpush("l1", {"a"});
        store.expire("l1", 0); // immediately expired

        store.rpush("l1", {"b"}); // pushes onto what is now an expired-and-evicted key
        check(store.ttl("l1") == -1, "pushing onto an expired key starts a fresh entry with no TTL");

        std::vector<std::string> contents = store.lrange("l1", 0, -1);
        check(contents.size() == 1 && contents[0] == "b",
              "the fresh entry after an expired push only contains the new element, not the old one");
    }

    void test_del_removes_even_with_ttl_set()
    {
        ListStore store;
        store.rpush("l1", {"a"});
        store.expire("l1", 100);
        check(store.del("l1") == true, "del() on a key with an active TTL returns true");
        check(store.exists("l1") == false, "key with an active TTL is fully gone after del()");
    }

} // namespace

int main()
{
    test_exists();
    test_del();
    test_ttl_on_key_states();
    test_expire_basic();
    test_expire_zero_is_immediate_expiry();
    test_rpush_onto_existing_key_preserves_ttl();
    test_lpush_onto_existing_key_preserves_ttl();
    test_rpush_brand_new_key_has_no_ttl();
    test_lpush_brand_new_key_has_no_ttl();
    test_push_onto_expired_key_starts_fresh_without_ttl();
    test_del_removes_even_with_ttl_set();

    std::printf("\n%d/%d checks passed\n", g_passed, g_total);
    return g_passed == g_total ? 0 : 1;
}