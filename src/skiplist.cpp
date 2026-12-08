#include "skiplist.h"
#include <cassert>
#include <cmath>

SkipList::SkipList()
    : level_(1), length_(0)
{
    // Header is a sentinel node that never holds real data. It starts with a
    // single level and grows in insert() when the list's level grows,
    // instead of allocating all kMaxLevel (32) levels up front.
    header_ = new SkipListNode(1, 0.0, "");
    header_->level[0].forward = nullptr;
    header_->level[0].span = 0;
    tail_ = nullptr;
}

SkipList::~SkipList()
{
    SkipListNode *node = header_->level[0].forward;
    delete header_;
    while (node != nullptr)
    {
        SkipListNode *next = node->level[0].forward;
        delete node;
        node = next;
    }
}

int SkipList::randomLevel()
{
    // xorshift64*: 8 bytes of state, plenty of quality for level selection.
    static uint64_t state = 0x9E3779B97F4A7C15ULL;
    int lvl = 1;
    // P(level i) = kP^(i-1), capped at kMaxLevel. kP = 0.25 means "two
    // random bits are both zero", so take two bits per step.
    while (lvl < kMaxLevel)
    {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        uint64_t r = state * 0x2545F4914F6CDD1DULL;
        if ((r >> 62) != 0)
            break;
        ++lvl;
    }
    return lvl;
}

void SkipList::insert(double score, const std::string &member)
{
    assert(!std::isnan(score) && "NaN scores must be rejected before reaching the skiplist");
    SkipListNode *update[kMaxLevel];
    unsigned long rank[kMaxLevel];

    SkipListNode *x = header_;
    for (int i = level_ - 1; i >= 0; --i)
    {
        // rank[i] accumulates the span walked at this level before update[i].
        rank[i] = (i == level_ - 1) ? 0 : rank[i + 1];
        while (x->level[i].forward != nullptr &&
               less(x->level[i].forward->score, x->level[i].forward->member, score, member))
        {
            rank[i] += x->level[i].span;
            x = x->level[i].forward;
        }
        update[i] = x;
    }

    int new_level = randomLevel();
    if (new_level > level_)
    {
        header_->level.resize(static_cast<size_t>(new_level), SkipListNode::Level{nullptr, 0});
        // New top levels: header currently spans the *entire* list at these
        // levels (since nothing above level_ exists yet), and they'll now
        // point at the new node instead.
        for (int i = level_; i < new_level; ++i)
        {
            rank[i] = 0;
            update[i] = header_;
            update[i]->level[i].span = length_;
        }
        level_ = new_level;
    }

    SkipListNode *node = new SkipListNode(new_level, score, member);
    for (int i = 0; i < new_level; ++i)
    {
        node->level[i].forward = update[i]->level[i].forward;
        update[i]->level[i].forward = node;

        node->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
        update[i]->level[i].span = (rank[0] - rank[i]) + 1;
    }

    // Levels above new_level that weren't touched still need their span
    // incremented by one, since a node was inserted below them.
    for (int i = new_level; i < level_; ++i)
    {
        update[i]->level[i].span++;
    }

    node->backward = (update[0] == header_) ? nullptr : update[0];
    if (node->level[0].forward != nullptr)
    {
        node->level[0].forward->backward = node;
    }
    else
    {
        tail_ = node;
    }
    ++length_;
}

bool SkipList::erase(double score, const std::string &member)
{
    SkipListNode *update[kMaxLevel];
    SkipListNode *x = header_;
    for (int i = level_ - 1; i >= 0; --i)
    {
        while (x->level[i].forward != nullptr &&
               less(x->level[i].forward->score, x->level[i].forward->member, score, member))
        {
            x = x->level[i].forward;
        }
        update[i] = x;
    }
    x = x->level[0].forward;
    if (x == nullptr || x->score != score || x->member != member)
    {
        return false;
    }

    for (int i = 0; i < level_; ++i)
    {
        if (update[i]->level[i].forward == x)
        {
            update[i]->level[i].span += x->level[i].span - 1;
            update[i]->level[i].forward = x->level[i].forward;
        }
        else
        {
            update[i]->level[i].span -= 1;
        }
    }
    if (x->level[0].forward != nullptr)
    {
        x->level[0].forward->backward = x->backward;
    }
    else
    {
        tail_ = x->backward;
    }
    while (level_ > 1 && header_->level[level_ - 1].forward == nullptr)
    {
        --level_;
    }
    delete x;
    --length_;
    return true;
}

std::optional<unsigned long> SkipList::getRank(double score, const std::string &member) const
{
    unsigned long rank = 0;
    SkipListNode *x = header_;
    for (int i = level_ - 1; i >= 0; --i)
    {
        while (x->level[i].forward != nullptr &&
               less(x->level[i].forward->score, x->level[i].forward->member, score, member))
        {
            rank += x->level[i].span;
            x = x->level[i].forward;
        }
    }
    x = x->level[0].forward;
    if (x != nullptr && x->score == score && x->member == member)
    {
        return rank; // rank currently = predecessor's cumulative span = 0-based rank of x
    }
    return std::nullopt;
}

const SkipListNode *SkipList::getByRank(unsigned long rank) const
{
    // The span-walk below is 1-based (traversed becomes x's 1-based rank the
    // moment x is stepped onto); getByRank's own contract is 0-based, so we
    // target rank+1 and compare against that, not against `rank` directly.
    unsigned long target = rank + 1;
    unsigned long traversed = 0;
    SkipListNode *x = header_;
    for (int i = level_ - 1; i >= 0; --i)
    {
        while (x->level[i].forward != nullptr && traversed + x->level[i].span <= target)
        {
            traversed += x->level[i].span;
            x = x->level[i].forward;
        }
    }
    if (traversed == target && x != header_)
    {
        return x;
    }
    return nullptr;
}