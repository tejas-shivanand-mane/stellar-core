#include "overlay/ShabdizConsensus.h"
#include "overlay/ShabdizTimeout.h"
#include <cassert>
#include <iostream>
#include <memory>
#include <random>

using Engine = stellar::ShabdizConsensus<int, std::string>;
using Kind = Engine::Kind;
using Message = Engine::Message;
using Block = Engine::Block;
using Pair = Engine::Pair;

std::string
digest(uint64_t view, std::string const& parent, std::string const& data)
{
    return std::to_string(view) + ":" + std::to_string(parent.size()) + ":" +
           parent + ":" + data;
}
Block
makeBlock(uint64_t view, std::string parent = "g", std::string data = "work")
{
    return Block{view, digest(view, parent, data), parent, data};
}
Message
msg(Kind kind, uint64_t view, Pair p = {}, int origin = 0)
{
    Message m;
    m.kind = kind;
    m.view = view;
    m.value = p;
    m.origin = origin;
    return m;
}
Message
proposal(Block const& b, bool slow = false, std::vector<int> selected = {})
{
    auto m = msg(slow ? Kind::SlowProposal : Kind::FastProposal, b.view,
                 {b.view, b.hash});
    m.block = b;
    m.selected = selected;
    return m;
}
size_t
count(std::vector<Engine::Outgoing> const& out, Kind kind)
{
    size_t n = 0;
    for (auto const& o : out)
        n += o.message.kind == kind;
    return n;
}

struct Fixture
{
    std::map<std::string, Block> blocks;
    std::optional<std::string> work;
    Engine e;
    Fixture(int self = 3, bool fastPathOnly = false,
            Engine::MemoryExperiment mode = Engine::MemoryExperiment::None,
            bool preparedPipeline = true)
        : e(
              self, {0, 1, 2, 3}, "g",
              [&](auto const& h) -> std::optional<Block> {
                  auto it = blocks.find(h);
                  if (it != blocks.end())
                      return it->second;
                  return {};
              },
              [&](Block const& b) { blocks[b.hash] = b; }, digest,
              [this](auto const&) { return work; },
              [](auto const& s) { return !s.empty(); }, false, fastPathOnly,
              preparedPipeline)
    {
        if (mode != Engine::MemoryExperiment::None)
            e.setMemoryExperiment(mode, 3, 5, 2);
        e.start();
        e.takeOutgoing();
    }
    Block
    add(uint64_t v, std::string parent = "g", std::string data = "work")
    {
        auto b = makeBlock(v, parent, data);
        blocks[b.hash] = b;
        return b;
    }
    void
    vote(Kind kind, Block const& b, std::initializer_list<int> senders)
    {
        for (int n : senders)
            e.receive(n, msg(kind, b.view, {b.view, b.hash}));
    }
    void
    enter(uint64_t v)
    {
        for (int n : {0, 1, 2})
            e.receive(n, msg(Kind::Wish, v));
        e.takeOutgoing();
    }
    void
    ready(int origin, Pair p, int sender, std::vector<int> deps = {})
    {
        auto r = msg(Kind::Ready, e.view(), p, origin);
        r.dependencies = deps;
        e.receive(sender, r);
    }
};

void
firstVoteCounts()
{
    Fixture f;
    auto a = f.add(1), b = f.add(1, "g", "other");
    f.e.receive(0, proposal(a)); // replica 3 prepares a
    f.vote(Kind::Prepare, b, {0});
    f.vote(Kind::Prepare, a, {0, 1, 1}); // 0 already prepared b
    assert(f.e.prepared().view == 0);
    f.vote(Kind::Prepare, a, {2});
    assert(f.e.prepared().hash == a.hash);
    f.vote(Kind::Commit, b, {0});
    f.vote(Kind::Commit, a, {0, 1, 1});
    assert(f.e.committed().view == 0);
    f.vote(Kind::Commit, a, {2});
    assert(f.e.committed().hash == a.hash);
}

void
fastPipeline()
{
    Fixture f;
    auto b = f.add(1), c = f.add(2, b.hash);
    assert(!f.e.votedForCurrentProposal());
    assert(!f.e.votedParentForSuccessor());
    f.e.receive(0, proposal(b));
    assert(f.e.votedParentForSuccessor() == b.hash);
    assert(f.e.votedForCurrentProposal());
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 1);
    // Per-view guard blocks an equivocating leader's second proposal.
    auto fork = f.add(1, "g", "fork");
    f.e.receive(0, proposal(fork));
    assert(f.e.votedParentForSuccessor() == b.hash);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0);
    f.vote(Kind::Prepare, b, {0, 1}); // local vote plus two peers
    assert(f.e.prepared().view == 1 && f.e.view() == 2 &&
           f.e.committed().view == 0);
    assert(f.e.fastProposalParent() == b.hash);
    assert(!f.e.votedForCurrentProposal());
    assert(!f.e.votedParentForSuccessor());
    f.e.receive(1, proposal(c));
    assert(count(f.e.takeOutgoing(), Kind::Prepare) ==
           1); // parent is prepared, not committed
    f.vote(Kind::Prepare, c, {0, 1});
    assert(f.e.prepared().view == 2 &&
           f.e.view() == 2); // must wait for previous commit
    assert(f.e.votedParentForSuccessor() == c.hash);
    f.vote(Kind::Commit, b, {0, 1, 2});
    assert(f.e.committed().view == 1 && f.e.view() == 3);
    assert(!f.e.votedParentForSuccessor());
    f.vote(Kind::Commit, c, {0, 1, 2});
    assert(f.e.fastProposalParent() == c.hash);
    auto executed = f.e.takeExecuted();
    assert(executed.size() == 2 && executed[0].hash == b.hash &&
           executed[1].hash == c.hash);
    f.vote(Kind::Commit, c, {0, 1, 2});
    assert(f.e.takeExecuted().empty());
    assert(f.e.retainedViews() == 2 && f.e.prepareHistorySize() == 1);
}

void
fastProposalGate()
{
    for (bool pipeline : {false, true})
    {
        Fixture f(1, false, Engine::MemoryExperiment::None, pipeline);
        auto parent = makeBlock(1);
        f.work = "child";
        f.e.receive(0, proposal(parent));
        f.vote(Kind::Prepare, parent, {0, 2});
        assert(f.e.view() == 2 && f.e.prepared().hash == parent.hash);
        assert(f.e.committed().view == 0);
        auto before = f.e.takeOutgoing();
        assert(count(before, Kind::Commit) == 1);
        assert(count(before, Kind::Collect) == 0);
        assert(count(before, Kind::FastProposal) == (pipeline ? 1u : 0u));
        f.e.workAvailable();
        assert(f.e.takeOutgoing().empty());
        f.vote(Kind::Commit, parent, {0, 2});
        assert(f.e.committed().hash == parent.hash);
        auto after = f.e.takeOutgoing();
        assert(count(after, Kind::FastProposal) == (pipeline ? 0u : 1u));
        auto const& outgoing = pipeline ? before : after;
        for (auto const& o : outgoing)
            if (o.message.kind == Kind::FastProposal)
                assert(o.message.block->parent == parent.hash && o.message.block->data == *f.work);
    }
}

void
pendingIngressParent()
{
    for (bool forceCollection : {false, true})
    {
        Fixture f;
        auto parent = makeBlock(1);
        if (forceCollection)
            f.e.setCollectionWindow(2, 1);
        assert(f.e.fastProposalParent() == "g");
        f.e.receive(0, proposal(parent));
        assert(f.e.votedParentForSuccessor().has_value() == !forceCollection);
        f.vote(Kind::Prepare, parent, {0, 1});
        assert(f.e.view() == 2 && f.e.committed().view == 0);
        if (forceCollection)
            assert(!f.e.fastProposalParent());
        else
        {
            assert(f.e.fastProposalParent() == parent.hash);
            f.e.receive(1, msg(Kind::Collect, 2));
            assert(!f.e.fastProposalParent());
        }
    }
}

void
memoryWindows()
{
    using Mode = Engine::MemoryExperiment;
    for (auto mode : {Mode::None, Mode::PausePruning})
    {
        Fixture f(3, false, mode);
        std::string parent = "g";
        size_t skipped = 0;
        for (uint64_t v = 1; v <= 10; ++v)
        {
            auto b = f.add(v, parent);
            f.e.receive(f.e.leader(v), proposal(b));
            f.vote(Kind::Prepare, b, {0, 1, 2});
            f.vote(Kind::Commit, b, {0, 1, 2});
            bool pause = mode == Mode::PausePruning &&
                         (v == 3 || v == 4 || v == 8 || v == 9);
            skipped += pause;
            assert(f.e.prepareHistorySize() == (pause ? 2 + (v - 3) % 5 : 1));
            assert(f.e.skippedPrunes() == skipped && f.e.droppedVotes() == 0);
            assert(f.e.committed().view == v);
            parent = b.hash;
        }
    }

    Fixture f(3, false, Mode::DropVotes);
    auto b = f.add(3);
    for (auto kind : {Kind::Prepare, Kind::Commit})
        for (uint64_t v = 1; v <= 10; ++v)
            f.e.receive(0, msg(kind, v, {v, b.hash}));
    assert(f.e.droppedVotes() == 8); // four affected views, two vote types
    f.enter(3); // WISH messages are delivered
    f.e.receive(0, msg(Kind::Committed, 0, {3, b.hash}));
    f.e.receive(1, msg(Kind::Committed, 0, {3, b.hash}));
    assert(f.e.committed().view == 3); // catch-up reports are still delivered
    f.enter(10);
    f.e.receive(0, msg(Kind::Commit, 4, {4, b.hash})); // late affected vote
    assert(f.e.droppedVotes() == 9 && f.e.skippedPrunes() == 0);
}

void
closeAndPrune()
{
    Fixture f;
    auto a = f.add(1), b = f.add(2, a.hash);
    f.enter(2);
    f.e.receive(1, msg(Kind::Collect, 2));
    assert(f.e.oldestOpenView() == 2);
    f.e.takeOutgoing();
    f.vote(Kind::Prepare, a, {0, 1, 2});
    assert(f.e.prepared().view == 0 &&
           count(f.e.takeOutgoing(), Kind::Commit) == 0);
    f.vote(Kind::Commit, a, {0, 1, 2});
    assert(f.e.committed().view == 1 &&
           f.e.prepared().view == 0); // closed view can commit
    // A pending future-view PREPARE must survive pruning of earlier history.
    Fixture g;
    auto x = g.add(1), y = g.add(2, x.hash);
    g.e.receive(0, proposal(x));
    g.vote(Kind::Prepare, x, {0, 1});
    g.e.receive(1, proposal(y));
    assert(g.e.prepareHistorySize() == 2);
    g.vote(Kind::Commit, x, {0, 1});
    assert(g.e.prepareHistorySize() ==
           2); // committing an old block must not prune y
    g.vote(Kind::Prepare, y, {0, 1});
    assert(g.e.prepareHistorySize() == 1);
}

void
dependencies()
{
    Fixture f;
    auto newer = f.add(1);
    Pair genesis{0, "g"};
    // Conditional READY cannot be justified by local block
    // knowledge/preparation.
    f.vote(Kind::Prepare, newer, {0, 1, 2}); // now view 2
    f.e.takeOutgoing();
    f.ready(0, genesis, 0, {1});
    f.ready(0, genesis, 1, {1});
    assert(count(f.e.takeOutgoing(), Kind::Ready) == 0);
    // Collecting origin 1 with a strictly higher view unblocks the dependency.
    for (int sender : {0, 1, 2})
        f.ready(1, {1, newer.hash}, sender);
    auto out = f.e.takeOutgoing();
    bool forwarded = false;
    for (auto const& o : out)
        if (o.message.kind == Kind::Ready && o.message.origin == 0)
        {
            assert(o.message.dependencies == std::vector<int>{1});
            forwarded = true;
        }
    assert(forwarded);
    // Initial conditional READY and later amplification are independent.
    Fixture g;
    auto hi = g.add(1);
    g.vote(Kind::Prepare, hi, {0, 1, 2});
    g.e.takeOutgoing();
    for (int n : {0, 1, 2})
        g.e.receive(n, msg(Kind::Echo, 2, genesis, 0));
    out = g.e.takeOutgoing();
    assert(count(out, Kind::Ready) == 1);
    for (auto const& o : out)
        if (o.message.kind == Kind::Ready)
            assert(o.message.dependencies == std::vector<int>{3});
    g.ready(0, genesis, 0);
    g.ready(0, genesis, 1);
    out = g.e.takeOutgoing();
    assert(count(out, Kind::Ready) == 1);
    // Echo only once per origin, even if that sender equivocates.
    Fixture h;
    h.e.receive(0, msg(Kind::Send, 1, genesis, 0));
    auto forged = msg(Kind::Send, 1, {100, "fake"}, 0);
    h.e.receive(0, forged);
    assert(count(h.e.takeOutgoing(), Kind::Echo) == 1);
    Fixture i;
    i.e.receive(1, msg(Kind::Send, 1, genesis, 0));
    assert(count(i.e.takeOutgoing(), Kind::Echo) ==
           0); // authenticated origin binding
}

void
slowProposalAndCatchup()
{
    Fixture f;
    f.enter(3);
    auto parent = f.add(1), child = f.add(3, parent.hash);
    auto p = proposal(child, true, {0, 1, 2});
    f.e.receive(2, p);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0);
    for (int origin : {0, 1, 2})
        for (int sender : {0, 1, 2})
            f.ready(origin, {1, parent.hash}, sender);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) ==
           1); // proposal resumed after collection
    // Additional higher local entries outside P must not change proposal
    // validation.
    Fixture g;
    g.enter(3);
    auto a = g.add(1), higher = g.add(2, a.hash), b = g.add(3, a.hash);
    for (int origin : {0, 1, 2})
        for (int sender : {0, 1, 2})
            g.ready(origin, {1, a.hash}, sender);
    for (int sender : {0, 1, 2})
        g.ready(3, {2, higher.hash}, sender);
    g.e.takeOutgoing();
    g.e.receive(2, proposal(b, true, {0, 1, 2}));
    assert(count(g.e.takeOutgoing(), Kind::Prepare) == 1);
    // Catch-up counts distinct senders reporting a block OR descendants.
    Fixture h;
    auto x = h.add(4), y = h.add(6, x.hash);
    h.e.receive(0, msg(Kind::Committed, 0, {4, x.hash}));
    h.e.receive(0, msg(Kind::Committed, 0, {4, x.hash}));
    assert(h.e.committed().view == 0);
    h.e.receive(1, msg(Kind::Committed, 0, {6, y.hash}));
    assert(h.e.committed().hash == x.hash);
    h.e.receive(2, msg(Kind::Committed, 0, {6, y.hash}));
    assert(h.e.committed().hash == y.hash);
    assert(h.e.takeExecuted().size() == 2);
    // Higher-view forks are never executed on top of an already committed
    // chain.
    auto fork = h.add(9, "g", "fork");
    for (int n : {0, 1, 2})
        h.e.receive(n, msg(Kind::Committed, 0, {9, fork.hash}));
    assert(h.e.committed().hash == y.hash && h.e.takeExecuted().empty());
}

void
malformedAndMissing()
{
    Fixture f;
    auto b = makeBlock(1);
    auto p = proposal(b);
    p.block->data = "tampered";
    f.e.receive(0, p);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0);
    f.e.receive(1, proposal(b));
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0);
    // Votes before block data cause a request and resume after verified reply.
    f.vote(Kind::Commit, b, {0, 1, 2});
    auto out = f.e.takeOutgoing();
    assert(count(out, Kind::GetBlock) > 0);
    auto response = msg(Kind::BlockData, 0, {1, b.hash});
    response.block = b;
    f.e.receive(0, response);
    assert(f.e.committed().view == 1);
    // One Byzantine wish cannot jump a view. Timers, not proposals, synchronize
    // it.
    Fixture g;
    g.e.receive(0, msg(Kind::Wish, 100));
    assert(g.e.view() == 1);
    g.e.receive(1, msg(Kind::Wish, 100));
    assert(g.e.view() ==
           100); // two wishes trigger self amplification, completing q=3
    assert(g.e.retainedViews() <= 2);
}

void
slowValidationBoundaries()
{
    Fixture f;
    f.enter(3);
    auto parent = f.add(1), higher = f.add(2, parent.hash),
         child = f.add(3, parent.hash);
    // Dependencies may be satisfied outside P, but do not constitute supp(P).
    for (int sender : {0, 1, 2})
        f.ready(3, {2, higher.hash}, sender);
    for (int origin : {0, 1, 2})
        for (int sender : {0, 1, 2})
            f.ready(origin, {1, parent.hash}, sender, {3});
    f.e.takeOutgoing();
    f.e.receive(2, proposal(child, true, {0, 1, 2}));
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0);
    f.ready(0, {1, parent.hash}, 0);
    f.ready(0, {1, parent.hash}, 0);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) ==
           0); // one distinct supporter
    f.ready(0, {1, parent.hash}, 1);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 1); // f+1 unconditional

    Fixture g;
    g.enter(3);
    auto a = g.add(1), conflict = g.add(1, "g", "conflict"),
         b = g.add(3, a.hash);
    for (int origin : {0, 1, 2})
        for (int sender : {0, 1, 2})
            g.ready(origin, {1, origin == 2 ? conflict.hash : a.hash}, sender);
    g.e.takeOutgoing();
    g.e.receive(2, proposal(b, true, {0, 1, 2}));
    assert(count(g.e.takeOutgoing(), Kind::Prepare) == 0); // maximum not unique

    Fixture h;
    h.enter(3);
    auto p = h.add(1), c = h.add(2, p.hash);
    // Still serve a slow proposal and its collection in the previous view.
    h.e.receive(1, proposal(c, true, {0, 1, 2}));
    h.e.takeOutgoing();
    for (int origin : {0, 1, 2})
        for (int sender : {0, 1, 2})
            h.e.receive(sender, msg(Kind::Ready, 2, {1, p.hash}, origin));
    assert(count(h.e.takeOutgoing(), Kind::Prepare) == 1);
    h.enter(4);
    h.e.receive(1, proposal(c, true, {0, 1, 2}));
    assert(count(h.e.takeOutgoing(), Kind::Prepare) == 0); // pruned view
}

void
leaderEligibility()
{
    Fixture f;
    assert(f.e.view() == 1 && f.e.leader(1) == 0 && f.e.quorum() == 3);
    f.e.setUnavailableLeaders({0, 1}); // too few reachable voters
    assert(f.e.takeOutgoing().empty());
    f.e.setUnavailableLeaders({0});
    assert(f.e.workLeader() == 1);
    auto out = f.e.takeOutgoing();
    assert(count(out, Kind::Wish) == 1 && out.back().message.view == 2);
    f.e.receive(1, msg(Kind::Wish, 2));
    f.e.receive(1, msg(Kind::Wish, 2));
    assert(f.e.view() == 1); // self plus one distinct sender is not a quorum
    f.e.receive(2, msg(Kind::Wish, 2));
    assert(f.e.view() == 2 && f.e.leader(2) == 1 && f.e.quorum() == 3);
    f.e.setUnavailableLeaders({}); // the link authenticated again
    f.enter(5);
    assert(f.e.workLeader() == 0);
    auto b = makeBlock(5);
    f.e.receive(0, proposal(b));
    assert(f.blocks.count(b.hash)); // proposal from the original slot owner is accepted
    assert(count(f.e.takeOutgoing(), Kind::Wish) == 0);

    Fixture fast(3, true);
    fast.e.setUnavailableLeaders({0});
    assert(fast.e.takeOutgoing().empty() && fast.e.view() == 1);
}

void
permanentExclusion()
{
    Fixture f;
    f.e.setUnavailableLeaders({2});
    auto boundary = f.add(1, "g", std::string{'\0', 2});
    f.e.receive(0, proposal(boundary));
    f.vote(Kind::Prepare, boundary, {0, 1});
    assert(f.e.prepared().hash == boundary.hash);

    // A descendant in the old schedule can certify the boundary during
    // recovery. The application must never execute that speculative suffix.
    auto speculative = f.add(2, boundary.hash);
    f.vote(Kind::Commit, speculative, {0, 1, 3});
    auto executed = f.e.takeExecuted();
    assert(executed.size() == 1 && executed.front().hash == boundary.hash);
    assert(f.e.leaderEpoch() == 0);
    auto ready = msg(Kind::PoolReady, 1, {1, boundary.hash});
    f.e.receive(0, ready);
    f.e.receive(0, ready);
    f.e.receive(1, msg(Kind::PoolReady, 1, {1, "other"}));
    assert(f.e.leaderEpoch() == 0);
    f.e.receive(1, ready);
    assert(f.e.leaderEpoch() == 1 && f.e.quorum() == 3);

    f.e.setUnavailableLeaders({}); // replica 2 reconnects
    assert(f.e.excludedProposers() == std::set<int>{2});
    for (uint64_t v = 2; v < 14; v += 3)
        assert(f.e.leader(v) == 1 && f.e.leader(v + 1) == 3 && f.e.leader(v + 2) == 0);
    f.vote(Kind::Commit, speculative, {0, 1, 2});
    assert(f.e.takeExecuted().empty()); // delayed votes from the old schedule
    auto next = f.add(2, boundary.hash, "new-work");
    f.e.takeOutgoing();
    auto m = proposal(next);
    m.epoch = 1;
    f.e.receive(2, m);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 0); // the excluded sender cannot propose
    f.e.receive(1, m);
    assert(count(f.e.takeOutgoing(), Kind::Prepare) == 1);
    for (Kind phase : {Kind::Prepare, Kind::Commit})
    {
        auto vote = msg(phase, 2, {2, next.hash});
        vote.epoch = 1;
        f.e.receive(0, vote);
        f.e.receive(2, vote); // a returning replica can still vote
    }
    assert(f.e.committed().hash == next.hash);
}

void
network(int n, int absent, unsigned seed, bool forceSlow, bool loseOldVotes,
        bool routedWork = false, bool fastPathOnly = false,
        size_t memoryBlocks = 0, uint64_t limit = 8,
        std::vector<uint64_t> crashAfter = {}, bool skipDisconnected = false,
        std::vector<int> crashOrder = {}, uint64_t scheduledRounds = 0,
        uint64_t reconnectAt = 0)
{
    struct Delivery
    {
        int from, to;
        Message m;
        bool work = false;
    };
    std::vector<int> members;
    for (int i = 0; i < n; ++i)
        members.push_back(i);
    std::vector<std::map<std::string, Block>> stores(n);
    std::vector<std::deque<std::string>> storeOrder(n);
    std::vector<std::unique_ptr<Engine>> engines(n);
    std::vector<std::vector<Block>> executed(n);
    std::vector<Delivery> pending;
    std::vector<std::set<uint64_t>> availableWork(n);
    std::set<int> offline(members.begin(), members.begin() + absent);
    std::set<int> crashed;
    bool reconnected = false;
    std::set<uint64_t> windowProposals;
    using Slot = std::pair<uint64_t, uint64_t>; // epoch, view
    std::map<Slot, std::set<int>> fastProposers;
    std::set<Slot> recovery;
    constexpr uint64_t firstView = 7;
    size_t injected = 0;
    uint64_t forwardedView = 0, forwardedEpoch = 0;
    std::mt19937 rng(seed);
    for (int i = absent; i < n; ++i)
    {
        engines[i] = std::make_unique<Engine>(
            i, members, "g",
            [&, i](auto const& h) -> std::optional<Block> {
                auto it = stores[i].find(h);
                if (it != stores[i].end())
                    return it->second;
                return {};
            },
            [&, i](auto const& b) {
                if (stores[i].emplace(b.hash, b).second && memoryBlocks)
                {
                    storeOrder[i].push_back(b.hash);
                    while (storeOrder[i].size() > memoryBlocks)
                    {
                        stores[i].erase(storeOrder[i].front());
                        storeOrder[i].pop_front();
                    }
                }
            }, digest,
            [&, i](auto const&) -> std::optional<std::string> {
                if (engines[i]->committed().view >= limit ||
                    (routedWork && !availableWork[i].count(engines[i]->view())))
                    return {};
                return "data" + std::to_string(engines[i]->view());
            },
            [](auto const& d) { return !d.empty(); }, false, fastPathOnly);
        if (scheduledRounds)
            engines[i]->setCollectionWindow(firstView, scheduledRounds);
        if (forceSlow)
            engines[i]->forceSlowViews(100);
    }
    auto drain = [&](int id) {
        // Only the ingress (last member) owns requests. Supply work to the
        // current leader, not every replica. Retry routing after view changes,
        // including when the old leader is one of the absent members.
        if (routedWork && id == n - 1 &&
            (forwardedView != engines[id]->view() ||
             forwardedEpoch != engines[id]->leaderEpoch()))
        {
            forwardedView = engines[id]->view();
            forwardedEpoch = engines[id]->leaderEpoch();
            int leader = engines[id]->workLeader();
            if (leader == id)
            {
                availableWork[id].insert(forwardedView);
                engines[id]->workAvailable();
            }
            else if (!offline.count(leader))
                pending.push_back(
                    {id, leader, msg(Kind::Prepare, forwardedView), true});
        }
        auto blocks = engines[id]->takeExecuted();
        executed[id].insert(executed[id].end(), blocks.begin(), blocks.end());
        for (auto const& o : engines[id]->takeOutgoing())
        {
            if (skipDisconnected)
            {
                Slot slot{o.message.epoch, o.message.view};
                if (o.message.kind == Kind::FastProposal)
                    fastProposers[slot].insert(id);
                if (o.message.kind == Kind::Wish || o.message.kind == Kind::Collect ||
                    o.message.kind == Kind::SlowProposal)
                    recovery.insert(slot);
            }
            if (scheduledRounds && (o.message.kind == Kind::FastProposal ||
                                    o.message.kind == Kind::SlowProposal))
            {
                auto v = o.message.view;
                bool inside = v >= firstView && v - firstView < scheduledRounds;
                assert((o.message.kind == Kind::SlowProposal) == inside);
                if (inside)
                    windowProposals.insert(v);
            }
            if (fastPathOnly)
                assert(o.message.kind == Kind::FastProposal ||
                       o.message.kind == Kind::Prepare ||
                       o.message.kind == Kind::Commit ||
                       o.message.kind == Kind::GetBlock ||
                       o.message.kind == Kind::BlockData);
            for (int j = absent; j < n; ++j)
                if (!offline.count(j) && j != id && (!o.to || *o.to == j))
                    pending.push_back({id, j, o.message});
        }
    };
    for (int i = absent; i < n; ++i)
    {
        engines[i]->start();
        drain(i);
    }
    size_t delivered = 0;
    for (int round = 0; round < 40; ++round)
    {
        while (!pending.empty())
        {
            assert(++delivered < 3000000);
            size_t index = rng() % pending.size();
            auto d = std::move(pending[index]);
            pending[index] = std::move(pending.back());
            pending.pop_back();
            // Crash-stop in-flight recipients as the ingress commits work.
            if (injected < crashAfter.size() &&
                engines.back()->committed().view >= crashAfter[injected])
            {
                int victim = crashOrder.empty() ? absent + static_cast<int>(injected)
                                                : crashOrder.at(injected);
                assert(victim < n - 1 && !offline.count(victim));
                offline.insert(victim);
                crashed.insert(victim);
                ++injected;
            }
            if (reconnectAt && !reconnected &&
                engines.back()->committed().view >= reconnectAt)
            {
                // Resume the actual stopped engines, including one several
                // schedule changes behind. They must learn every exclusion.
                assert(injected == crashAfter.size());
                offline.clear();
                reconnected = true;
                for (int i : crashed)
                    engines[i]->setUnavailableLeaders({});
            }
            if (skipDisconnected && !offline.count(d.to))
            {
                // Observations arrive at different times on different hosts.
                engines[d.to]->setUnavailableLeaders(offline);
                drain(d.to);
            }
            if (offline.count(d.to))
                continue;
            if (d.work)
            {
                availableWork[d.to].insert(d.m.view);
                engines[d.to]->workAvailable();
                drain(d.to);
                continue;
            }
            // One late replica misses old phase votes but can catch up via
            // reports.
            if (loseOldVotes && d.to == n - 1 && d.m.view <= 2 &&
                (d.m.kind == Kind::Prepare || d.m.kind == Kind::Commit))
                continue;
            engines[d.to]->receive(d.from, d.m);
            if (rng() % 7 == 0)
                engines[d.to]->receive(d.from, d.m);
            drain(d.to);
        }
        bool finished = true;
        for (int i = absent; i < n; ++i)
            if (!offline.count(i))
                finished &= engines[i]->committed().view >= limit;
        if (finished)
            break;
        // With crash evidence, the live quorum must keep committing without
        // any timer expiry, even when several consecutive owners are absent.
        assert(!skipDisconnected);
        for (int i = absent; i < n; ++i)
        {
            if (offline.count(i))
                continue;
            engines[i]->timeout();
            engines[i]->retransmit();
            drain(i);
        }
    }
    assert(windowProposals.size() == scheduledRounds);
    assert(injected == crashAfter.size());
    assert(reconnected == (reconnectAt != 0));
    for (int i = absent; i < n; ++i)
    {
        if (offline.count(i))
            continue;
        if (skipDisconnected)
        {
            auto& engine = *engines[i];
            auto epoch = engine.leaderEpoch();
            assert(epoch == engines.back()->leaderEpoch());
            assert(engine.excludedProposers() == crashed);
            auto survivors = members.size() - crashed.size();
            assert(engine.proposerCount() == survivors && engine.quorum() == 7);
            engine.setUnavailableLeaders({}); // every connection appears healthy again
            for (auto start : {limit - 2 * survivors + 1, limit - survivors + 1})
            {
                assert(start > epoch);
                std::set<int> lap;
                for (auto v = start; v < start + survivors; ++v)
                {
                    int owner = engine.leader(v);
                    assert(!crashed.count(owner) && lap.insert(owner).second);
                    Slot slot{epoch, v};
                    assert(fastProposers.at(slot) == std::set<int>{owner});
                    assert(!recovery.count(slot));
                    assert(std::any_of(executed[i].begin(), executed[i].end(),
                                       [v](Block const& b) {
                                           return b.view == v && !Engine::isLeaderPoolBlock(b.data);
                                       }));
                }
            }
        }
        if (engines[i]->committed().view < limit)
            std::cerr << "stalled n=" << n << " absent=" << absent
                      << " seed=" << seed << " slow=" << forceSlow
                      << " lose=" << loseOldVotes << " node=" << i
                      << " routed=" << routedWork
                      << " view=" << engines[i]->view()
                      << " prepared=" << engines[i]->prepared().view
                      << " committed=" << engines[i]->committed().view << "\n";
        assert(engines[i]->committed().view >= limit);
        assert(engines[i]->retainedViews() <= 2);
        assert(engines[i]->prepareHistorySize() <= 3);
        assert(executed[i].size() == executed.back().size());
        for (size_t j = 0; j < executed[i].size(); ++j)
        {
            assert(executed[i][j].hash == executed.back()[j].hash);
            if (j)
                assert(executed[i][j].parent == executed[i][j - 1].hash);
        }
    }
}

void
fastPathOnlyBoundaries()
{
    Fixture f(3, true);
    // An absent leader stalls. Timeouts and recovery messages cannot silently
    // activate recovery or manufacture normal-path progress.
    f.e.forceSlowViews(20);
    f.e.timeout();
    f.e.retransmit();
    for (int n : {0, 1, 2})
    {
        f.e.receive(n, msg(Kind::Wish, 5));
        f.e.receive(n, msg(Kind::Committed, 0, {5, "missing"}));
    }
    assert(f.e.view() == 1 && f.e.committed().view == 0);
    assert(f.e.takeOutgoing().empty());
    auto b = makeBlock(1);
    f.e.receive(0, proposal(b, true, {0, 1, 2}));
    assert(f.e.takeOutgoing().empty());
    assert(f.e.takeExecuted().empty());

    // The same fast proposal validation and commit quorum still apply.
    auto bad = b;
    bad.data += "tampered";
    f.e.receive(0, proposal(bad));
    assert(f.e.takeOutgoing().empty());
    f.e.receive(0, proposal(b));
    f.vote(Kind::Prepare, b, {0, 1}); // plus own PREPARE
    f.vote(Kind::Commit, b, {0});    // plus own COMMIT: below quorum
    assert(f.e.takeExecuted().empty());
    f.vote(Kind::Commit, b, {1});
    assert(f.e.committed().hash == b.hash);
    assert(f.e.takeExecuted().size() == 1);
    auto outgoing = f.e.takeOutgoing();
    assert(count(outgoing, Kind::Committed) == 0);
    assert(count(outgoing, Kind::Collect) == 0);
    f.e.retransmit();
    assert(f.e.takeOutgoing().empty());
}

int
main()
{
    using namespace std::chrono_literals;
    auto stalled = stellar::shabdizViewTimeout(15689);
    assert(stellar::shabdizViewTimeout(0) == 2s);
    assert(stalled > 2s && stalled < 2200ms);
    assert(stellar::shabdizViewTimeout(15690) > stalled);
    assert(stellar::shabdizViewTimeout(UINT64_MAX) > stalled);
    leaderEligibility();
    permanentExclusion();
    firstVoteCounts();
    fastPathOnlyBoundaries();
    fastPipeline();
    fastProposalGate();
    pendingIngressParent();
    closeAndPrune();
    memoryWindows();
    dependencies();
    slowProposalAndCatchup();
    malformedAndMissing();
    slowValidationBoundaries();
    network(4, 0, 1, false, false, true, false, 0, 70, {}, false, {}, 50);
    int schedules = 1;
    for (int n : {4, 7, 8, 16})
        for (unsigned seed = 0; seed < 12; ++seed)
            for (bool slow : {false, true})
                for (int absent : {0, (n - 1) / 3})
                {
                    network(n, absent, seed, slow, seed % 2 == 0);
                    ++schedules;
                }
    // Keep the ingress alive. Lose three leaders after healthy commits and
    // continue through several full rotations with exactly a quorum left.
    network(10, 0, 5, false, false, true, false, 0, 60, {7, 18, 29});
    ++schedules;
    for (unsigned seed = 0; seed < 12; ++seed)
    {
        std::vector<int> victims = seed % 2 ? std::vector<int>{0, 1, 2}
                                            : std::vector<int>{1, 6, 7};
        network(10, 0, seed, false, false, true, false, 0, 80, {7, 18, 29},
                true, victims);
        ++schedules;
    }
    network(10, 0, 13, false, false, true, false, 100, 80, {7, 18, 29},
            true, {4, 5, 6}, 50);
    ++schedules;
    network(48, 0, 1, false, false);
    network(48, 15, 2, true, false);
    schedules += 2;
    for (int n : {4, 7, 8, 16})
        for (unsigned seed = 0; seed < 4; ++seed)
            for (bool slow : {false, true})
                for (int absent : {0, (n - 1) / 3})
                {
                    network(n, absent, seed, slow, seed % 2 == 0, true);
                    ++schedules;
                }
    network(48, 0, 1, false, false, true);
    network(48, 15, 2, true, false, true);
    schedules += 2;
    for (int n : {4, 7, 8, 16, 48})
        for (unsigned seed = 0; seed < 4; ++seed)
            for (bool routed : {false, true})
            {
                // Even a forced-collection request is inert in fast-only mode.
                network(n, 0, seed, true, false, routed, true);
                ++schedules;
            }
    // Fast-only runs continue committing across repeated history eviction,
    // including when only the ingress initially owns each batch.
    network(4, 0, 11, false, false, false, true, 100, 256);
    network(7, 0, 12, false, false, true, true, 100, 256);
    schedules += 2;
    std::cout << "Shabdiz rules and " << schedules
              << " randomized network schedules passed\n";
}
