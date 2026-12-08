#ifndef RESPSTORE_SKIPLIST_H
#define RESPSTORE_SKIPLIST_H

#include <string>
#include <vector>
#include <optional>
#include <utility>
#include <cstdint>

// Skip list ordered by (score, member), ties broken lexicographically by
// member. Supports O(log n) insert, erase, rank lookup, and rank-indexed
// range queries via per-level span counters (classic Redis zset design).
//
// This structure does NOT own a member->score map; ZsetStore keeps that
// separately for O(1) ZSCORE and to know a member's *old* score before
// relocating it here. SkipList itself only ever sees explicit
// (score, member) pairs from the caller.

struct SkipListNode
{
    std::string member;
    double score;
    SkipListNode *backward;

    struct Level
    {
        SkipListNode *forward;
        unsigned long span;
    };
    std::vector<Level> level;

    SkipListNode(int num_levels, double s, std::string m)
        : member(std::move(m)), score(s), backward(nullptr), level(num_levels) {}
};

class SkipList
{
public:
    SkipList();
    ~SkipList();

    SkipList(const SkipList &) = delete;
    SkipList &operator=(const SkipList &) = delete;

    // Inserts (score, member). Caller guarantees this exact (score, member)
    // pair is not already present (ZsetStore is responsible for erasing the
    // old entry first if the member is being re-scored).
    void insert(double score, const std::string &member);

    // Removes the exact (score, member) pair. Returns false if not found.
    bool erase(double score, const std::string &member);

    // 0-based rank in ascending (score, member) order. nullopt if not found.
    std::optional<unsigned long> getRank(double score, const std::string &member) const;

    // 0-based rank-indexed lookup. nullptr if rank is out of range.
    const SkipListNode *getByRank(unsigned long rank) const;

    unsigned long length() const { return length_; }

private:
    static constexpr int kMaxLevel = 32;
    static constexpr double kP = 0.25;

    SkipListNode *header_;
    SkipListNode *tail_;
    int level_; // current highest level in use, 1-based
    unsigned long length_;

    // One generator shared by every skiplist (the server is single-
    // threaded). Each SkipList used to embed its own std::mt19937, about 5 KB
    // of state, which made a one-member sorted set cost ~6 KB (F8).
    static int randomLevel();

    static bool less(double s1, const std::string &m1, double s2, const std::string &m2)
    {
        if (s1 != s2)
            return s1 < s2;
        return m1 < m2;
    }
};

#endif