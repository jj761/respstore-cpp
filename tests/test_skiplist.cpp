#include "skiplist.h"
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <random>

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

    void test_insert_and_length()
    {
        SkipList sl;
        check(sl.length() == 0, "new skiplist has length 0");
        sl.insert(1.0, "a");
        sl.insert(2.0, "b");
        sl.insert(3.0, "c");
        check(sl.length() == 3, "length after 3 inserts");
    }

    void test_rank_ascending_score()
    {
        SkipList sl;
        sl.insert(3.0, "c");
        sl.insert(1.0, "a");
        sl.insert(2.0, "b");
        check(sl.getRank(1.0, "a") == std::optional<unsigned long>(0), "rank of lowest score is 0");
        check(sl.getRank(2.0, "b") == std::optional<unsigned long>(1), "rank of middle score is 1");
        check(sl.getRank(3.0, "c") == std::optional<unsigned long>(2), "rank of highest score is 2");
    }

    void test_rank_tiebreak_lexicographic()
    {
        SkipList sl;
        // All same score -- must order purely by member name.
        sl.insert(5.0, "zebra");
        sl.insert(5.0, "apple");
        sl.insert(5.0, "mango");
        check(sl.getRank(5.0, "apple") == std::optional<unsigned long>(0), "tie: apple ranks first");
        check(sl.getRank(5.0, "mango") == std::optional<unsigned long>(1), "tie: mango ranks second");
        check(sl.getRank(5.0, "zebra") == std::optional<unsigned long>(2), "tie: zebra ranks third");
    }

    void test_mixed_duplicate_and_unique_scores()
    {
        SkipList sl;
        sl.insert(1.0, "a");
        sl.insert(1.0, "b"); // tie with "a" -> b after a
        sl.insert(2.0, "c");
        sl.insert(0.5, "d");  // lowest
        sl.insert(1.0, "aa"); // tie group: a, aa, b (lexicographic)
        // Expected ascending order: d(0.5), a(1.0), aa(1.0), b(1.0), c(2.0)
        check(sl.getRank(0.5, "d") == std::optional<unsigned long>(0), "mixed: d rank 0");
        check(sl.getRank(1.0, "a") == std::optional<unsigned long>(1), "mixed: a rank 1");
        check(sl.getRank(1.0, "aa") == std::optional<unsigned long>(2), "mixed: aa rank 2");
        check(sl.getRank(1.0, "b") == std::optional<unsigned long>(3), "mixed: b rank 3");
        check(sl.getRank(2.0, "c") == std::optional<unsigned long>(4), "mixed: c rank 4");
    }

    void test_get_by_rank()
    {
        SkipList sl;
        sl.insert(10.0, "x");
        sl.insert(20.0, "y");
        sl.insert(30.0, "z");
        const SkipListNode *n0 = sl.getByRank(0);
        const SkipListNode *n1 = sl.getByRank(1);
        const SkipListNode *n2 = sl.getByRank(2);
        check(n0 != nullptr && n0->member == "x" && n0->score == 10.0, "getByRank(0) == x");
        check(n1 != nullptr && n1->member == "y" && n1->score == 20.0, "getByRank(1) == y");
        check(n2 != nullptr && n2->member == "z" && n2->score == 30.0, "getByRank(2) == z");
        check(sl.getByRank(3) == nullptr, "getByRank out of range returns nullptr");
    }

    void test_rank_missing_returns_nullopt()
    {
        SkipList sl;
        sl.insert(1.0, "a");
        check(sl.getRank(1.0, "not-present") == std::nullopt, "rank of absent member is nullopt");
        check(sl.getRank(99.0, "a") == std::nullopt, "rank of present member at wrong score is nullopt");
    }

    void test_erase_basic()
    {
        SkipList sl;
        sl.insert(1.0, "a");
        sl.insert(2.0, "b");
        sl.insert(3.0, "c");
        check(sl.erase(2.0, "b") == true, "erase existing (score, member) returns true");
        check(sl.length() == 2, "length decremented after erase");
        check(sl.getRank(2.0, "b") == std::nullopt, "erased member no longer ranked");
        check(sl.getRank(1.0, "a") == std::optional<unsigned long>(0), "rank of a unaffected by erasing b");
        check(sl.getRank(3.0, "c") == std::optional<unsigned long>(1), "rank of c shifts down after erasing b");
    }

    void test_erase_missing_returns_false()
    {
        SkipList sl;
        sl.insert(1.0, "a");
        check(sl.erase(99.0, "a") == false, "erase with wrong score returns false");
        check(sl.erase(1.0, "not-present") == false, "erase of absent member returns false");
        check(sl.length() == 1, "length unchanged after failed erases");
    }

    void test_erase_all_then_reinsert()
    {
        SkipList sl;
        sl.insert(1.0, "a");
        sl.insert(2.0, "b");
        check(sl.erase(1.0, "a") == true, "erase first of two");
        check(sl.erase(2.0, "b") == true, "erase second of two");
        check(sl.length() == 0, "length 0 after erasing everything");
        check(sl.getByRank(0) == nullptr, "getByRank(0) on empty list is nullptr");
        // Reinsert after fully empty -- checks header/tail bookkeeping wasn't left corrupt.
        sl.insert(5.0, "fresh");
        check(sl.length() == 1, "reinsert after empty works");
        check(sl.getRank(5.0, "fresh") == std::optional<unsigned long>(0), "reinsert rank correct");
    }

    void test_large_scale_rank_consistency()
    {
        // Insert 1000 members, mixed duplicate/unique scores, and cross-check
        // every member's skiplist rank against an independently sorted vector.
        // This is the scale test the plan specifies for the eventual zset suite;
        // running it here validates the skiplist layer alone first.
        SkipList sl;
        std::vector<std::pair<double, std::string>> entries;
        std::mt19937 gen(42);
        std::uniform_int_distribution<int> score_dist(0, 49); // heavy duplication -> lots of ties

        for (int i = 0; i < 1000; ++i)
        {
            double score = static_cast<double>(score_dist(gen));
            std::string member = "member" + std::to_string(i);
            entries.push_back({score, member});
            sl.insert(score, member);
        }

        check(sl.length() == 1000, "1000 inserts -> length 1000");

        std::vector<std::pair<double, std::string>> sorted_entries = entries;
        std::sort(sorted_entries.begin(), sorted_entries.end(),
                  [](const auto &a, const auto &b)
                  {
                      if (a.first != b.first)
                          return a.first < b.first;
                      return a.second < b.second;
                  });

        bool all_ranks_correct = true;
        for (unsigned long i = 0; i < sorted_entries.size(); ++i)
        {
            auto rank = sl.getRank(sorted_entries[i].first, sorted_entries[i].second);
            if (rank != std::optional<unsigned long>(i))
            {
                all_ranks_correct = false;
                break;
            }
        }
        check(all_ranks_correct, "1000-member rank matches independently sorted order");

        bool all_by_rank_correct = true;
        for (unsigned long i = 0; i < sorted_entries.size(); ++i)
        {
            const SkipListNode *n = sl.getByRank(i);
            if (n == nullptr || n->score != sorted_entries[i].first || n->member != sorted_entries[i].second)
            {
                all_by_rank_correct = false;
                break;
            }
        }
        check(all_by_rank_correct, "1000-member getByRank matches independently sorted order");

        // Delete a middle element, verify ranks shift correctly for everything after it.
        unsigned long mid = sorted_entries.size() / 2;
        check(sl.erase(sorted_entries[mid].first, sorted_entries[mid].second) == true,
              "erase middle element of 1000");
        check(sl.length() == 999, "length 999 after erasing middle element");

        bool ranks_shifted_correctly = true;
        for (unsigned long i = mid + 1; i < sorted_entries.size(); ++i)
        {
            auto rank = sl.getRank(sorted_entries[i].first, sorted_entries[i].second);
            if (rank != std::optional<unsigned long>(i - 1))
            {
                ranks_shifted_correctly = false;
                break;
            }
        }
        check(ranks_shifted_correctly, "ranks after deleted middle element shift down by 1");

        bool ranks_before_unaffected = true;
        for (unsigned long i = 0; i < mid; ++i)
        {
            auto rank = sl.getRank(sorted_entries[i].first, sorted_entries[i].second);
            if (rank != std::optional<unsigned long>(i))
            {
                ranks_before_unaffected = false;
                break;
            }
        }
        check(ranks_before_unaffected, "ranks before deleted middle element unaffected");
    }

} // namespace

int main()
{
    test_insert_and_length();
    test_rank_ascending_score();
    test_rank_tiebreak_lexicographic();
    test_mixed_duplicate_and_unique_scores();
    test_get_by_rank();
    test_rank_missing_returns_nullopt();
    test_erase_basic();
    test_erase_missing_returns_false();
    test_erase_all_then_reinsert();
    test_large_scale_rank_consistency();

    std::cout << g_passed << "/" << g_total << " checks passed\n";
    return (g_passed == g_total) ? 0 : 1;
}