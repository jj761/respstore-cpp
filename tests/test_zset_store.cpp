#include "datastore/zset_store.h"
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <random>
#include <cmath>

namespace
{

    int g_total = 0;
    int g_passed = 0;

    void check(bool cond, const std::string &label)
    {
        ++g_total;
        if (cond)
        {
            ++g_passed;
            std::cout << "[PASS] " << label << "\n";
        }
        else
        {
            std::cout << "[FAIL] " << label << "\n";
        }
    }

    void test_zadd_basic()
    {
        ZsetStore zs;
        long long added = zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}});
        check(added == 3, "zadd: 3 new members returns count 3");
        check(zs.zcard("z1") == 3, "zadd: zcard reflects 3 members");
    }

    void test_zadd_update_existing_not_counted()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        long long added = zs.zadd("z1", {{5.0, "a"}, {2.0, "b"}});
        check(added == 1, "zadd: re-scoring existing member not counted, only new one is");
        check(zs.zscore("z1", "a") == std::optional<double>(5.0), "zadd: re-score actually updated score");
        check(zs.zcard("z1") == 2, "zadd: zcard reflects update + 1 new, not 3");
    }

    void test_zadd_same_score_noop()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        long long added = zs.zadd("z1", {{1.0, "a"}});
        check(added == 0, "zadd: re-adding same member at same score adds 0");
        check(zs.zscore("z1", "a") == std::optional<double>(1.0), "zadd: score unchanged on same-score no-op");
    }

    void test_zscore_missing()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        check(zs.zscore("z1", "nope") == std::nullopt, "zscore: missing member is nullopt");
        check(zs.zscore("missing_key", "a") == std::nullopt, "zscore: missing key is nullopt");
    }

    void test_zrank_ascending()
    {
        ZsetStore zs;
        zs.zadd("z1", {{30.0, "c"}, {10.0, "a"}, {20.0, "b"}});
        check(zs.zrank("z1", "a") == std::optional<long long>(0), "zrank: lowest score rank 0");
        check(zs.zrank("z1", "b") == std::optional<long long>(1), "zrank: mid score rank 1");
        check(zs.zrank("z1", "c") == std::optional<long long>(2), "zrank: highest score rank 2");
    }

    void test_zrank_missing()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        check(zs.zrank("z1", "nope") == std::nullopt, "zrank: missing member is nullopt");
        check(zs.zrank("missing_key", "a") == std::nullopt, "zrank: missing key is nullopt");
    }

    void test_zrank_tiebreak_lexicographic()
    {
        ZsetStore zs;
        zs.zadd("z1", {{5.0, "zebra"}, {5.0, "apple"}, {5.0, "mango"}});
        check(zs.zrank("z1", "apple") == std::optional<long long>(0), "zrank tie: apple first");
        check(zs.zrank("z1", "mango") == std::optional<long long>(1), "zrank tie: mango second");
        check(zs.zrank("z1", "zebra") == std::optional<long long>(2), "zrank tie: zebra third");
    }

    void test_zincrby_new_member()
    {
        ZsetStore zs;
        double new_score = zs.zincrby("z1", 5.0, "a");
        check(new_score == 5.0, "zincrby: new member gets score == increment");
        check(zs.zscore("z1", "a") == std::optional<double>(5.0), "zincrby: new member persisted correctly");
    }

    void test_zincrby_existing_member()
    {
        ZsetStore zs;
        zs.zadd("z1", {{10.0, "a"}});
        double new_score = zs.zincrby("z1", 3.5, "a");
        check(new_score == 13.5, "zincrby: existing member incremented correctly");
        check(zs.zscore("z1", "a") == std::optional<double>(13.5), "zincrby: incremented score persisted");
    }

    void test_zincrby_negative()
    {
        ZsetStore zs;
        zs.zadd("z1", {{10.0, "a"}});
        double new_score = zs.zincrby("z1", -4.0, "a");
        check(new_score == 6.0, "zincrby: negative increment decreases score");
    }

    void test_zincrby_updates_rank()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}});
        // a starts at rank 0; bump it above c.
        zs.zincrby("z1", 10.0, "a");
        check(zs.zrank("z1", "a") == std::optional<long long>(2), "zincrby: rank updates after score change moves member to top");
        check(zs.zrank("z1", "b") == std::optional<long long>(0), "zincrby: other members' ranks shift accordingly");
        check(zs.zrank("z1", "c") == std::optional<long long>(1), "zincrby: other members' ranks shift accordingly (c)");
    }

    void test_zrange_full()
    {
        ZsetStore zs;
        zs.zadd("z1", {{3.0, "c"}, {1.0, "a"}, {2.0, "b"}});
        auto result = zs.zrange("z1", 0, -1);
        check(result.size() == 3, "zrange 0 -1: returns all 3 members");
        check(result[0].first == "a" && result[1].first == "b" && result[2].first == "c",
              "zrange 0 -1: ascending score order");
    }

    void test_zrange_partial()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}, {4.0, "d"}, {5.0, "e"}});
        auto result = zs.zrange("z1", 1, 3);
        check(result.size() == 3, "zrange 1 3: returns 3 members");
        check(result[0].first == "b" && result[1].first == "c" && result[2].first == "d",
              "zrange 1 3: correct slice");
    }

    void test_zrange_negative_indices()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}, {4.0, "d"}, {5.0, "e"}});
        auto result = zs.zrange("z1", -2, -1);
        check(result.size() == 2, "zrange -2 -1: returns last 2 members");
        check(result[0].first == "d" && result[1].first == "e", "zrange -2 -1: correct tail slice");
    }

    void test_zrange_start_after_stop()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}});
        auto result = zs.zrange("z1", 5, 1);
        check(result.empty(), "zrange start > stop: empty result");
    }

    void test_zrange_missing_key()
    {
        ZsetStore zs;
        auto result = zs.zrange("missing_key", 0, -1);
        check(result.empty(), "zrange on missing key: empty result, not an error");
    }

    void test_zcard_and_exists()
    {
        ZsetStore zs;
        check(zs.zcard("nope") == 0, "zcard on missing key is 0");
        check(zs.exists("nope") == false, "exists on missing key is false");
        zs.zadd("z1", {{1.0, "a"}});
        check(zs.zcard("z1") == 1, "zcard reflects 1 member");
        check(zs.exists("z1") == true, "exists true after zadd");
    }

    // --- ZREM coverage (new: ZREM added as a Phase 4 follow-up, deferred
    // from Session 7). ZsetStore had no removal path when the rest of this
    // file was written -- these functions are additive, not replacements
    // for anything above. ---

    void test_zrem_basic()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}});
        long long removed = zs.zrem("z1", {"b"});
        check(removed == 1, "zrem: removing one existing member returns count 1");
        check(zs.zscore("z1", "b") == std::nullopt, "zrem: removed member no longer scored");
        check(zs.zscore("z1", "a") == std::optional<double>(1.0), "zrem: untouched member unaffected");
        check(zs.zcard("z1") == 2, "zrem: zcard reflects removal");
    }

    void test_zrem_nonexistent_member()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        long long removed = zs.zrem("z1", {"nope"});
        check(removed == 0, "zrem: removing a non-member returns count 0");
        check(zs.zcard("z1") == 1, "zrem: key untouched when member wasn't present");
    }

    void test_zrem_missing_key()
    {
        ZsetStore zs;
        long long removed = zs.zrem("missing_key", {"a"});
        check(removed == 0, "zrem: missing key returns count 0, not an error");
        check(zs.exists("missing_key") == false, "zrem: missing key still doesn't exist afterward");
    }

    void test_zrem_multiple_mixed_existence()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}});
        long long removed = zs.zrem("z1", {"a", "nope", "c"});
        check(removed == 2, "zrem: only existing members among several are counted");
        check(zs.zcard("z1") == 1, "zrem: only b remains after mixed removal");
        check(zs.zscore("z1", "b") == std::optional<double>(2.0), "zrem: b's score unaffected by removal of others");
    }

    void test_zrem_empties_key()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}});
        zs.zrem("z1", {"a", "b"});
        check(zs.exists("z1") == false, "zrem: key is erased once its last member is removed");
        check(zs.zcard("z1") == 0, "zrem: zcard is 0 for a key erased by zrem");
    }

    void test_zrem_then_readd()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}});
        zs.zrem("z1", {"a"});
        long long added = zs.zadd("z1", {{5.0, "a"}});
        check(added == 1, "zrem then zadd: re-added member counts as new, not an update");
        check(zs.zscore("z1", "a") == std::optional<double>(5.0), "zrem then zadd: fresh score correct");
        check(zs.zrank("z1", "a") == std::optional<long long>(0), "zrem then zadd: rank correct for fresh single-member set");
    }

    void test_zrem_rank_shifts_for_remaining_members()
    {
        ZsetStore zs;
        zs.zadd("z1", {{1.0, "a"}, {2.0, "b"}, {3.0, "c"}, {4.0, "d"}});
        zs.zrem("z1", {"b"});
        check(zs.zrank("z1", "a") == std::optional<long long>(0), "zrem rank shift: a stays rank 0");
        check(zs.zrank("z1", "c") == std::optional<long long>(1), "zrem rank shift: c shifts down to rank 1");
        check(zs.zrank("z1", "d") == std::optional<long long>(2), "zrem rank shift: d shifts down to rank 2");
        auto range = zs.zrange("z1", 0, -1);
        check(range.size() == 3, "zrem rank shift: zrange reflects 3 remaining members");
    }

    void test_zrem_large_scale_matches_manual_tracking()
    {
        // Exercises a true deletion at scale through the real ZsetStore API,
        // now that ZREM exists -- the pre-ZREM large-scale test below could
        // only simulate deletion via a large negative zincrby, since no
        // removal path existed at the time it was written.
        ZsetStore zs;
        std::vector<std::pair<double, std::string>> entries;
        for (int i = 0; i < 500; ++i)
        {
            entries.push_back({static_cast<double>(i), "m" + std::to_string(i)});
        }
        zs.zadd("big", entries);

        std::vector<std::string> to_remove;
        for (int i = 0; i < 500; i += 2)
        {
            to_remove.push_back("m" + std::to_string(i));
        }
        long long removed = zs.zrem("big", to_remove);
        check(removed == 250, "zrem large scale: removed count matches (250 even-indexed members)");
        check(zs.zcard("big") == 250, "zrem large scale: remaining count matches");

        bool all_even_gone = true;
        bool all_odd_present = true;
        for (int i = 0; i < 500; ++i)
        {
            std::string m = "m" + std::to_string(i);
            bool present = zs.zscore("big", m).has_value();
            if (i % 2 == 0 && present)
                all_even_gone = false;
            if (i % 2 != 0 && !present)
                all_odd_present = false;
        }
        check(all_even_gone, "zrem large scale: all even-indexed members removed");
        check(all_odd_present, "zrem large scale: all odd-indexed members remain");

        auto range = zs.zrange("big", 0, -1);
        check(range.size() == 250, "zrem large scale: zrange size matches remaining count");
        bool ascending_ok = true;
        for (size_t i = 1; i < range.size(); ++i)
        {
            if (!(range[i - 1].second < range[i].second))
            {
                ascending_ok = false;
                break;
            }
        }
        check(ascending_ok, "zrem large scale: zrange remains correctly ascending after removals");
    }

    void test_large_scale_1000_members()
    {
        // Plan-specified scale test at the ZsetStore level (mirrors
        // test_skiplist.cpp's own 1000-member test, but exercised through the
        // ZsetStore API -- zadd/zscore/zrank/zrange -- not the raw SkipList).
        ZsetStore zs;
        std::vector<std::pair<double, std::string>> entries;
        std::mt19937 gen(7);
        std::uniform_int_distribution<int> score_dist(0, 49);

        for (int i = 0; i < 1000; ++i)
        {
            double score = static_cast<double>(score_dist(gen));
            std::string member = "m" + std::to_string(i);
            entries.push_back({score, member});
        }
        long long added = zs.zadd("big", entries);
        check(added == 1000, "large scale: 1000 distinct members all newly added");
        check(zs.zcard("big") == 1000, "large scale: zcard is 1000");

        std::vector<std::pair<double, std::string>> sorted_entries = entries;
        std::sort(sorted_entries.begin(), sorted_entries.end(),
                  [](const auto &a, const auto &b)
                  {
                      if (a.first != b.first)
                          return a.first < b.first;
                      return a.second < b.second;
                  });

        bool ranks_ok = true;
        for (long long i = 0; i < static_cast<long long>(sorted_entries.size()); ++i)
        {
            auto rank = zs.zrank("big", sorted_entries[i].second);
            if (rank != std::optional<long long>(i))
            {
                ranks_ok = false;
                break;
            }
        }
        check(ranks_ok, "large scale: zrank matches independently sorted order for all 1000");

        auto full_range = zs.zrange("big", 0, -1);
        bool range_ok = (full_range.size() == 1000);
        if (range_ok)
        {
            for (size_t i = 0; i < full_range.size(); ++i)
            {
                if (full_range[i].first != sorted_entries[i].second ||
                    full_range[i].second != sorted_entries[i].first)
                {
                    range_ok = false;
                    break;
                }
            }
        }
        check(range_ok, "large scale: zrange 0 -1 matches independently sorted order exactly");

        // Delete-equivalent: re-score a middle element far below everything else
        // and confirm ranks shift correctly -- there's no ZREM, so this is the
        // available way to exercise a rank-reshuffle at scale (see the scope
        // note on ZsetStore itself for why ZREM isn't implemented).
        long long mid = static_cast<long long>(sorted_entries.size()) / 2;
        const std::string &mid_member = sorted_entries[mid].second;
        zs.zincrby("big", -1000.0, mid_member); // now the lowest score in the set
        check(zs.zrank("big", mid_member) == std::optional<long long>(0),
              "large scale: re-scored middle element moves to rank 0");

        bool shifted_ok = true;
        for (long long i = 0; i < mid; ++i)
        {
            auto rank = zs.zrank("big", sorted_entries[i].second);
            if (rank != std::optional<long long>(i + 1))
            {
                shifted_ok = false;
                break;
            }
        }
        check(shifted_ok, "large scale: ranks before the moved element shift up by 1");
    }

} // namespace

int main()
{
    test_zadd_basic();
    test_zadd_update_existing_not_counted();
    test_zadd_same_score_noop();
    test_zscore_missing();
    test_zrank_ascending();
    test_zrank_missing();
    test_zrank_tiebreak_lexicographic();
    test_zincrby_new_member();
    test_zincrby_existing_member();
    test_zincrby_negative();
    test_zincrby_updates_rank();
    test_zrange_full();
    test_zrange_partial();
    test_zrange_negative_indices();
    test_zrange_start_after_stop();
    test_zrange_missing_key();
    test_zcard_and_exists();
    test_zrem_basic();
    test_zrem_nonexistent_member();
    test_zrem_missing_key();
    test_zrem_multiple_mixed_existence();
    test_zrem_empties_key();
    test_zrem_then_readd();
    test_zrem_rank_shifts_for_remaining_members();
    test_zrem_large_scale_matches_manual_tracking();
    test_large_scale_1000_members();

    std::cout << g_passed << "/" << g_total << " checks passed\n";
    return (g_passed == g_total) ? 0 : 1;
}