#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace stellar
{
// Shabdiz, Algorithm 1 and section 10.2 (November 2026 paper).
// No transport or application globals: other benchmark protocols do not use
// this state. Block storage is external, separate from retained consensus
// state.
template <typename Node, typename Hash> class ShabdizConsensus
{
  public:
    using View = uint64_t;
    struct Pair
    {
        View view = 0;
        Hash hash{};
        bool
        operator==(Pair const& b) const
        {
            return view == b.view && hash == b.hash;
        }
        bool
        operator<(Pair const& b) const
        {
            return std::tie(view, hash) < std::tie(b.view, b.hash);
        }
    };
    struct Block
    {
        View view = 0;
        Hash hash{}, parent{};
        std::string data;
    };
    enum class Kind : uint32_t
    {
        FastProposal,
        SlowProposal,
        Prepare,
        Commit,
        Collect,
        Send,
        Echo,
        Ready,
        Committed,
        Wish,
        GetBlock,
        BlockData,
        LeaderPool,
        PoolReady
    };
    enum class MemoryExperiment { None, DropVotes, PausePruning };
    struct Message
    {
        Kind kind = Kind::Prepare;
        View view = 0; // consensus/collection view, not target view
        Pair value;
        Node origin{}; // SEND origin, authenticated at SEND receipt
        std::vector<Node> dependencies; // empty or one process identity
        std::vector<Node> selected;     // slow proposal's P
        std::optional<Block> block;
        View epoch = 0; // committed roster block that opened this schedule
    };
    struct Outgoing
    {
        Message message;
        std::optional<Node> to; // empty means direct broadcast to fixed members
    };
    using ReadBlock = std::function<std::optional<Block>(Hash const&)>;
    using WriteBlock = std::function<void(Block const&)>;
    using Digest = std::function<Hash(View, Hash const&, std::string const&)>;
    using TakeData = std::function<std::optional<std::string>(Hash const&)>;
    using ValidateData = std::function<bool(std::string const&)>;

  private:
    using Dependency = std::optional<Node>;
    using ReadyVotes = std::map<Node, std::set<Dependency>>;
    struct OriginState
    {
        bool echoed = false, echoDelivered = false, amplified = false;
        std::map<Pair, std::set<Node>> echoes;
        std::map<Pair, ReadyVotes> readies, pending;
    };
    struct ViewState
    {
        std::optional<Hash> prepareSent;
        bool fastProposed = false, slowProposed = false;
        bool votedFastData = false;
        bool collectSent = false, sendSent = false;
        bool forceSlow = false;
        std::vector<Message> proposals;
        // Count only the first vote from a sender in each phase.
        std::set<Node> prepareSenders, commitSenders;
        struct VoteCount
        {
            size_t prepares = 0, commits = 0;
        };
        std::map<Hash, VoteCount> votes;
        std::map<Node, OriginState> origins;
        std::map<Node, Pair> collection;
        std::optional<std::pair<Pair, std::vector<Node>>> slowPlan;
    };
    Node mSelf;
    std::vector<Node> mMembers;
    size_t mF, mQuorum;
    Hash mGenesis;
    View mView = 0, mOpen = 0, mConfirmed = 0, mHighestWish = 0;
    uint64_t mTimerGeneration = 0;
    Pair mPrepared, mCommitted;
    std::set<Pair> mPS;
    std::map<View, ViewState> mViews;
    std::map<Node, Pair> mReports;
    std::map<Node, View> mWishes;
    // A roster block terminates its epoch. Only its committed descendants in
    // the new epoch can extend it. Voters and quorum sizes are always fixed.
    View mEpoch = 0;
    std::vector<Node> mLeaders;
    std::set<Node> mExcluded;
    std::map<Node, std::string> mPoolReports;
    std::string mDesiredPool;
    bool mProposePool = false;
    std::optional<Block> mNewPool;
    std::set<Node> mReady;
    std::map<View, Hash> mClosedPools; // at most one entry per permanent removal
    std::map<Node, std::deque<Message>> mEpochInbox;
    std::set<Node> mUnavailableLeaders;
    std::map<View, std::vector<std::pair<Node, Message>>> mFuture;
    std::deque<std::pair<Node, Message>> mInbox;
    std::set<Hash> mMissing;
    std::vector<Outgoing> mOutgoing;
    std::vector<Block> mExecuted;
    ReadBlock mRead;
    WriteBlock mWrite;
    Digest mDigest;
    TakeData mTakeData;
    ValidateData mValidate;
    bool mRunning = false, mStarted = false, mReportsDirty = false;
    bool mKeepPrepareHistory = false;
    bool mFastPathOnly = false;
    bool mPreparedPipeline = true;
    MemoryExperiment mMemoryExperiment = MemoryExperiment::None;
    View mMemoryStart = 0, mMemoryPeriod = 1, mMemoryLength = 0;
    uint64_t mDroppedVotes = 0, mSkippedPrunes = 0;

    bool
    inMemoryWindow(View v) const
    {
        return v >= mMemoryStart && (v - mMemoryStart) % mMemoryPeriod < mMemoryLength;
    }

    size_t mForceSlow = 0;
    View mWindowFirst = 0, mWindowCount = 0;

    bool
    member(Node const& n) const
    {
        return std::binary_search(mMembers.begin(), mMembers.end(), n);
    }
    bool
    retained(View v) const
    {
        return v <= mView && (mView == 0 || v >= mView - 1);
    }
    Message
    message(Kind kind, View view, Pair const& value = {}) const
    {
        Message m;
        m.kind = kind;
        m.view = view;
        m.value = value;
        m.origin = mSelf;
        return m;
    }
    void
    emit(Message m, std::optional<Node> to = {})
    {
        m.epoch = mEpoch;
        if (!to || *to == mSelf)
            mInbox.emplace_back(mSelf, m);
        mOutgoing.push_back({std::move(m), to});
    }
    std::optional<Block>
    block(Hash const& h)
    {
        if (h == mGenesis)
            return Block{0, mGenesis, mGenesis, {}};
        auto b = mRead(h);
        if (!b && mMissing.insert(h).second)
            emit(message(Kind::GetBlock, 0, Pair{0, h}));
        return b;
    }
    bool
    validBlock(Message const& m)
    {
        if (!m.block)
            return true;
        auto const& b = *m.block;
        if (!b.view || b.hash == mGenesis || b.hash == b.parent ||
            !(m.value == Pair{b.view, b.hash}) || !validPayload(b.data) ||
            mDigest(b.view, b.parent, b.data) != b.hash)
            return false;
        mWrite(b);
        mMissing.erase(b.hash);
        mReportsDirty = true;
        return true;
    }
    bool
    validPayload(std::string const& data) const
    {
        if (!isLeaderPoolBlock(data))
            return mValidate(data);
        if (mFastPathOnly || data.size() == 1 || data.size() - 1 > mF)
            return false;
        int prev = -1;
        for (size_t i = 1; i < data.size(); ++i)
        {
            auto index = static_cast<unsigned char>(data[i]);
            if (index >= mMembers.size() || index <= prev)
                return false;
            prev = index;
        }
        return true;
    }
    // Workload batches start with a decimal transaction ID. Reserve a NUL
    // prefix for a canonical list of fixed-membership indices to remove.
    std::string
    poolPayload(std::set<Node> const& excluded) const
    {
        std::string data(1, '\0');
        for (auto const& n : excluded)
        {
            auto pos = std::lower_bound(mMembers.begin(), mMembers.end(), n);
            data.push_back(static_cast<char>(pos - mMembers.begin()));
        }
        return data;
    }
    void
    reportPool()
    {
        auto m = message(Kind::LeaderPool, 0);
        m.selected.assign(mUnavailableLeaders.begin(), mUnavailableLeaders.end());
        emit(m);
    }
    std::optional<std::string>
    proposalData(Pair const& parent)
    {
        if (mProposePool && !mNewPool && mCommitted.view)
            return mDesiredPool;
        return mTakeData(parent.hash);
    }
    void
    installPool()
    {
        auto boundary = std::move(*mNewPool);
        mNewPool.reset();
        mReady.clear();
        mClosedPools.emplace(boundary.view, boundary.hash);
        Node previousLeader = leader(boundary.view);
        mEpoch = boundary.view;
        // Removal is permanent for this run, including after reconnect.
        for (size_t i = 1; i < boundary.data.size(); ++i)
            mExcluded.insert(mMembers[static_cast<unsigned char>(boundary.data[i])]);
        mLeaders.clear();
        for (auto const& n : mMembers)
            if (!mExcluded.count(n))
                mLeaders.push_back(n);
        // Continue in member order immediately after the boundary proposer.
        auto next =
            std::upper_bound(mLeaders.begin(), mLeaders.end(), previousLeader);
        std::rotate(mLeaders.begin(), next, mLeaders.end());
        mPoolReports.clear();
        mProposePool = false;
        mViews.clear();
        mFuture.clear();
        mWishes.clear();
        mMissing.clear();
        mPS.clear();
        mPS.insert(mCommitted);
        mPrepared = mCommitted;
        mView = mConfirmed = mHighestWish = mCommitted.view;
        ++mTimerGeneration;
        enter(mView + 1);
        for (auto& [sender, packets] : mEpochInbox)
            for (auto& packet : packets)
                if (packet.epoch == mEpoch)
                    mInbox.emplace_back(sender, std::move(packet));
        mEpochInbox.clear();
        for (auto const& n : mExcluded)
            mUnavailableLeaders.erase(n);
        mDesiredPool = poolPayload(mUnavailableLeaders);
        if (!mUnavailableLeaders.empty())
            reportPool();
    }
    bool
    targetBlock(Pair const& p)
    {
        auto b = block(p.hash);
        if (!b || b->view != p.view)
            return false;
        if (!p.view)
            return p.hash == mGenesis;
        auto parent = block(b->parent);
        return parent && parent->view < b->view;
    }
    bool
    dependencyMet(ViewState const& s, Pair const& p, Dependency const& d) const
    {
        if (!d)
            return true;
        auto it = s.collection.find(*d);
        return it != s.collection.end() && it->second.view > p.view;
    }
    // Choose a quorum with a unique block at the maximum view. No enumeration
    // of all quorum subsets. Freeze the choice when first valid, even if the
    // workload has not yet supplied a batch (the proof uses this selection
    // time).
    std::optional<std::pair<Pair, std::vector<Node>>>
    select(ViewState const& s) const
    {
        std::set<Pair> candidates;
        for (auto const& x : s.collection)
            candidates.insert(x.second);
        for (auto c = candidates.rbegin(); c != candidates.rend(); ++c)
        {
            std::vector<Node> selected;
            for (auto const& x : s.collection)
                if (x.second == *c)
                    selected.push_back(x.first);
            for (auto const& x : s.collection)
                if (x.second.view < c->view)
                    selected.push_back(x.first);
            if (selected.size() >= mQuorum)
            {
                selected.resize(mQuorum);
                return std::make_pair(*c, selected);
            }
        }
        return {};
    }
    std::optional<Pair>
    maximum(ViewState const& s, std::vector<Node> const& selected) const
    {
        if (selected.size() != mQuorum ||
            std::set<Node>(selected.begin(), selected.end()).size() != mQuorum)
            return {};
        Pair best{0, mGenesis};
        for (auto const& n : selected)
        {
            auto it = s.collection.find(n);
            if (it == s.collection.end())
                return {};
            if (it->second.view > best.view)
                best = it->second;
        }
        for (auto const& n : selected)
        {
            auto const& p = s.collection.at(n);
            if (p.view == best.view && !(p.hash == best.hash))
                return {};
        }
        return best;
    }
    bool
    supported(ViewState const& s, std::vector<Node> const& selected,
              Pair const& best) const
    {
        for (auto const& n : selected)
        {
            if (!(s.collection.at(n) == best))
                continue;
            auto oi = s.origins.find(n);
            if (oi == s.origins.end())
                continue;
            auto ri = oi->second.readies.find(best);
            if (ri == oi->second.readies.end())
                continue;
            size_t unconditional = 0;
            for (auto const& r : ri->second)
                unconditional += r.second.count(Dependency{}) != 0;
            if (unconditional >= mF + 1)
                return true;
        }
        return false;
    }
    View
    nextEligibleView(View slot) const
    {
        View next = slot;
        if (mUnavailableLeaders.empty())
            return next;
        for (size_t i = 0; i < mLeaders.size(); ++i)
        {
            if (!mUnavailableLeaders.count(leader(next)))
                break;
            if (next == std::numeric_limits<View>::max())
                return slot;
            ++next;
        }
        return next;
    }
    void
    wishPastUnavailableLeader()
    {
        if (!mView || mUnavailableLeaders.empty())
            return;
        // Finish the preceding prepared block before asking peers to skip
        // beyond its retained vote window. The ordinary recovery timeout
        // remains available if that block cannot obtain its commit quorum.
        if (mPrepared.view == mView - 1 && mCommitted.view < mPrepared.view)
            return;
        View next = nextEligibleView(mView);
        if (next > mView && next > mHighestWish)
        {
            // Keep processing this view until a quorum advances. Replicas
            // with different reachability still agree on each slot's owner.
            mHighestWish = next;
            emit(message(Kind::Wish, next));
        }
    }
    void
    enter(View v)
    {
        if (v <= mView)
            return;
        mView = v;
        mOpen = v - 1;
        mMissing.clear(); // rederive outstanding fetches from retained roots
        mReportsDirty = true;
        auto& state = mViews[v];
        state.forceSlow = mForceSlow > 0 || inCollectionWindow(v);
        if (mForceSlow)
            --mForceSlow;
        for (auto it = mViews.begin(); it != mViews.end();)
            if (it->first < v - 1)
                it = mViews.erase(it);
            else
                ++it;
        for (auto it = mFuture.begin(); it != mFuture.end();)
        {
            if (it->first > v)
                break;
            if (it->first >= v - 1)
                for (auto& pending : it->second)
                    mInbox.push_back(std::move(pending));
            it = mFuture.erase(it);
        }
    }
    void
    requestNext()
    {
        if (mView == std::numeric_limits<View>::max())
            throw std::overflow_error("Shabdiz view exhausted");
        mConfirmed = mView;
        ++mTimerGeneration;
        enter(mView + 1);
    }
    void
    processWish(Node const& sender, View wish)
    {
        auto& old = mWishes[sender];
        old = std::max(old, wish);
        std::vector<View> ws;
        for (auto const& w : mWishes)
            ws.push_back(w.second);
        std::sort(ws.rbegin(), ws.rend());
        if (ws.size() >= mF + 1 && ws[mF] > mHighestWish)
        {
            mHighestWish = ws[mF];
            emit(message(Kind::Wish, mHighestWish));
        }
        if (ws.size() >= mQuorum && ws[mQuorum - 1] > mConfirmed)
        {
            mConfirmed = ws[mQuorum - 1];
            ++mTimerGeneration;
            enter(mConfirmed);
        }
    }
    void
    process(Node const& sender, Message const& m)
    {
        if (!member(sender) || m.dependencies.size() > 1 ||
            (!m.dependencies.empty() && !member(m.dependencies.front())))
            return;
        // An explicitly selected benchmark ablation, not a recovery-capable
        // protocol. Block fetching remains available for delayed proposal data.
        if (mFastPathOnly && m.kind != Kind::FastProposal &&
            m.kind != Kind::Prepare && m.kind != Kind::Commit &&
            m.kind != Kind::GetBlock && m.kind != Kind::BlockData)
            return;
        if (m.kind == Kind::GetBlock)
        {
            auto b = mRead(m.value.hash);
            if (b)
            {
                auto reply =
                    message(Kind::BlockData, 0, Pair{b->view, b->hash});
                reply.block = *b;
                emit(reply, sender);
            }
            return;
        }
        if (m.kind == Kind::BlockData)
        {
            // Only import requested blocks; unsolicited data is not a vote.
            if (mMissing.count(m.value.hash))
                validBlock(m);
            return;
        }
        if (m.kind == Kind::PoolReady)
        {
            // Announce only after local commit. A quorum ready to switch means
            // at least f+1 correct replicas can help stragglers learn the block.
            if (!m.value.view || (m.view && m.view != m.value.view))
                return;
            bool pending = mNewPool && mNewPool->view == m.value.view &&
                           mNewPool->hash == m.value.hash;
            if (pending)
                mReady.insert(sender);
            auto installed = mClosedPools.find(m.value.view);
            if (m.view && !(sender == mSelf) &&
                (pending || (installed != mClosedPools.end() &&
                             installed->second == m.value.hash)))
                emit(message(Kind::PoolReady, 0, m.value), sender);
            if (m.value.view > mReports[sender].view)
            {
                mReports[sender] = m.value;
                mReportsDirty = true;
            }
            return;
        }
        if (m.kind == Kind::Committed)
        {
            if (m.value.view > mReports[sender].view)
            {
                mReports[sender] = m.value;
                mReportsDirty = true;
            }
            return;
        }
        if (m.epoch != mEpoch)
        {
            // A peer may commit the boundary first. Retain bounded, distinct
            // early messages until the local commit; a tag never installs a pool.
            if (m.epoch > mEpoch && m.view > m.epoch)
            {
                auto& q = mEpochInbox[sender];
                if (q.size() < 2 * mMembers.size() + 16 &&
                    std::none_of(q.begin(), q.end(), [&](Message const& x) {
                        return x.epoch == m.epoch && x.view == m.view &&
                               x.kind == m.kind && x.value == m.value &&
                               x.origin == m.origin && x.dependencies == m.dependencies &&
                               x.selected == m.selected;
                    }))
                    q.push_back(m);
            }
            return;
        }
        if (m.kind == Kind::LeaderPool)
        {
            if (m.selected.size() > mF ||
                !std::is_sorted(m.selected.begin(), m.selected.end()) ||
                std::adjacent_find(m.selected.begin(), m.selected.end()) != m.selected.end() ||
                std::any_of(m.selected.begin(), m.selected.end(),
                            [&](Node const& n) { return !member(n) || n == sender; }))
                return;
            mPoolReports[sender] =
                poolPayload({m.selected.begin(), m.selected.end()});
            size_t matching = std::count_if(
                mPoolReports.begin(), mPoolReports.end(),
                [&](auto const& p) { return p.second == mDesiredPool; });
            mProposePool = !mUnavailableLeaders.empty() && matching >= mQuorum;
            return;
        }
        if (m.view <= mEpoch)
            return;
        if (m.kind == Kind::Wish)
        {
            processWish(sender, m.view);
            return;
        }
        if (m.view > mView)
        {
            // Deduplicate retransmissions before the view becomes active.
            auto& pending = mFuture[m.view];
            auto same = [&](auto const& x) {
                return x.first == sender && x.second.kind == m.kind &&
                       x.second.value == m.value &&
                       x.second.origin == m.origin &&
                       x.second.dependencies == m.dependencies &&
                       x.second.selected == m.selected;
            };
            if (std::none_of(pending.begin(), pending.end(), same))
                pending.emplace_back(sender, m);
            return;
        }
        if (!retained(m.view) || !m.view)
            return;
        auto& s = mViews[m.view];
        switch (m.kind)
        {
        case Kind::FastProposal:
        case Kind::SlowProposal:
            if (!(sender == leader(m.view)) || m.value.view != m.view ||
                !m.block || (m.kind == Kind::FastProposal && m.view != mView) ||
                (m.kind == Kind::SlowProposal &&
                 m.selected.size() != mQuorum) ||
                std::any_of(s.proposals.begin(), s.proposals.end(),
                            [&](auto const& p) { return p.kind == m.kind; }) ||
                !validBlock(m))
                return;
            // A correct leader sends one proposal. Keep both path variants to
            // permit a pending slow proposal while its prerequisites arrive.
            s.proposals.push_back(m);
            break;
        case Kind::Prepare:
        case Kind::Commit:
            if (m.value.view != m.view)
                return;
            if (m.kind == Kind::Prepare)
            {
                if (s.prepareSenders.insert(sender).second)
                    ++s.votes[m.value.hash].prepares;
            }
            else if (s.commitSenders.insert(sender).second)
                ++s.votes[m.value.hash].commits;
            break;
        case Kind::Collect:
            if (!(sender == leader(m.view)) || m.view != mView || s.sendSent)
                return;
            mOpen = mView; // close BEFORE taking the prepared snapshot
            s.sendSent = true;
            emit(message(Kind::Send, m.view, mPrepared));
            break;
        case Kind::Send:
        {
            if (!(m.origin == sender))
                return;
            auto& o = s.origins[sender];
            if (o.echoed)
                return;
            o.echoed = true;
            auto echo = message(Kind::Echo, m.view, m.value);
            echo.origin = sender;
            emit(echo);
            break;
        }
        case Kind::Echo:
            if (member(m.origin))
                s.origins[m.origin].echoes[m.value].insert(sender);
            break;
        case Kind::Ready:
            if (member(m.origin))
            {
                Dependency d;
                if (!m.dependencies.empty())
                    d = m.dependencies.front();
                s.origins[m.origin].pending[m.value][sender].insert(d);
            }
            break;
        default:
            break;
        }
    }
    bool
    collectionRules(View v, ViewState& s)
    {
        bool changed = false;
        for (auto& entry : s.origins)
        {
            auto const& origin = entry.first;
            auto& o = entry.second;
            for (auto const& e : o.echoes)
            {
                if (!o.echoDelivered && e.second.size() >= mQuorum)
                {
                    o.echoDelivered = true;
                    changed = true;
                    auto r = message(Kind::Ready, v, e.first);
                    r.origin = origin;
                    if (mPS.count(e.first))
                        emit(r);
                    else if (e.first.view < mPrepared.view)
                    {
                        r.dependencies.push_back(mSelf);
                        emit(r);
                    }
                }
            }
            for (auto pi = o.pending.begin(); pi != o.pending.end();)
            {
                for (auto si = pi->second.begin(); si != pi->second.end();)
                {
                    for (auto di = si->second.begin(); di != si->second.end();)
                    {
                        if (dependencyMet(s, pi->first, *di))
                        {
                            changed |= o.readies[pi->first][si->first]
                                           .insert(*di)
                                           .second;
                            di = si->second.erase(di);
                        }
                        else
                            ++di;
                    }
                    if (si->second.empty())
                        si = pi->second.erase(si);
                    else
                        ++si;
                }
                if (pi->second.empty())
                    pi = o.pending.erase(pi);
                else
                    ++pi;
            }
            for (auto const& r : o.readies)
            {
                if (!o.amplified && r.second.size() >= mF + 1)
                {
                    o.amplified = true;
                    changed = true;
                    auto reply = message(Kind::Ready, v, r.first);
                    reply.origin = origin;
                    std::set<Node> dependencies;
                    for (auto const& sender : r.second)
                        for (auto const& d : sender.second)
                            if (d)
                                dependencies.insert(*d);
                    if (!dependencies.empty())
                        reply.dependencies.push_back(*dependencies.begin());
                    emit(reply);
                }
                if (r.second.size() >= mQuorum && !s.collection.count(origin))
                {
                    s.collection.emplace(origin, r.first);
                    changed = true;
                    // Select at the FIRST valid collection, before processing
                    // another delivery or waiting for client work.
                    if (mSelf == leader(v) && !s.slowPlan)
                        s.slowPlan = select(s);
                }
            }
        }
        return changed;
    }
    bool
    fastParentReady(View v, ViewState const& s) const
    {
        return v && mPrepared.view == v - 1 &&
               (v <= 1 || mCommitted.view >= v - 2) && !s.forceSlow;
    }
    bool
    mayExtendPrepared() const
    {
        return mPreparedPipeline || mCommitted == mPrepared;
    }
    bool
    proposalRules(View v, ViewState& s)
    {
        bool changed = false;
        if (mSelf == leader(v) && v == mView && !s.fastProposed &&
            !s.collectSent)
        {
            if (!fastParentReady(v, s))
            {
                if (mFastPathOnly)
                    return false; // wait; never replace a failed fast path
                s.collectSent = true;
                changed = true;
                emit(message(Kind::Collect, v));
            }
            else if (mayExtendPrepared())
            {
                if (auto data = proposalData(mPrepared))
                {
                    Block b{v, mDigest(v, mPrepared.hash, *data), mPrepared.hash,
                            *data};
                    auto p = message(Kind::FastProposal, v, Pair{v, b.hash});
                    p.block = b;
                    s.fastProposed = true;
                    changed = true;
                    emit(p);
                }
            }
        }
        if (mSelf == leader(v) && s.collectSent && !s.slowProposed &&
            s.slowPlan && s.slowPlan->first.view < v &&
            targetBlock(s.slowPlan->first))
        {
            if (auto data = proposalData(s.slowPlan->first))
            {
                Block b{v, mDigest(v, s.slowPlan->first.hash, *data),
                        s.slowPlan->first.hash, *data};
                auto p = message(Kind::SlowProposal, v, Pair{v, b.hash});
                p.block = b;
                p.selected = s.slowPlan->second;
                s.slowProposed = true;
                changed = true;
                emit(p);
            }
        }
        for (auto const& p : s.proposals)
        {
            if (s.prepareSent || !targetBlock(p.value))
                continue;
            auto const& b = *p.block;
            bool acceptable = false;
            if (p.kind == Kind::FastProposal)
                acceptable = v == mView && mPrepared.view == v - 1 &&
                             b.parent == mPrepared.hash;
            else if (auto best = maximum(s, p.selected))
                acceptable = best->view < v && b.parent == best->hash &&
                             supported(s, p.selected, *best);
            if (isLeaderPoolBlock(b.data) &&
                (b.data != mDesiredPool || b.data.size() - 1 >= mLeaders.size()))
                acceptable = false;
            if (acceptable)
            {
                s.prepareSent = b.hash;
                s.votedFastData = p.kind == Kind::FastProposal && !isLeaderPoolBlock(b.data);
                mPS.insert(p.value);
                changed = true;
                emit(message(Kind::Prepare, v, p.value));
            }
        }
        return changed;
    }
    bool
    commitChain(Pair const& target)
    {
        if (mNewPool || target.view <= mCommitted.view)
            return false;
        std::vector<Block> chain;
        auto b = block(target.hash);
        if (!b || b->view != target.view)
            return false;
        while (b->hash != mCommitted.hash)
        {
            if (b->view <= mCommitted.view)
                return false; // not an extension
            chain.push_back(*b);
            auto parent = block(b->parent);
            if (!parent || parent->view >= b->view)
                return false;
            b = std::move(parent);
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            mExecuted.push_back(*it);
            mCommitted = {it->view, it->hash};
            if (isLeaderPoolBlock(it->data))
            {
                // Old-epoch descendants can certify this boundary during
                // recovery. Never execute or report that speculative suffix.
                mNewPool = *it;
                emit(message(Kind::PoolReady, it->view, mCommitted));
                break;
            }
        }
        if (!mFastPathOnly)
        {
            emit(message(Kind::Committed, 0, mCommitted));
            mReportsDirty = true;
        }
        return true;
    }
    bool
    votingRules(View v, ViewState& s)
    {
        bool changed = false;
        for (auto const& [hash, count] : s.votes)
        {
            Pair p{v, hash};
            if (mOpen <= v && mPrepared.view < v &&
                (count.prepares >= mQuorum || count.commits >= mF + 1) &&
                targetBlock(p))
            {
                mPrepared = p;
                changed = true;
                if (mMemoryExperiment == MemoryExperiment::PausePruning && inMemoryWindow(v))
                    ++mSkippedPrunes;
                else if (!mKeepPrepareHistory)
                    for (auto it = mPS.begin();
                         it != mPS.end() && it->view < v;)
                        it = mPS.erase(it);
                emit(message(Kind::Commit, v, p));
            }
            if (count.commits >= mQuorum)
                changed |= commitChain(p);
        }
        return changed;
    }
    bool
    catchUp()
    {
        if (!mReportsDirty)
            return false;
        mReportsDirty = false;
        // Each sender contributes one report. Walk a shared tip once and add
        // its sender count to each ancestor, including ancestors of forks.
        std::map<Pair, size_t> tips, ancestors;
        for (auto const& [sender, tip] : mReports)
            if (tip.view > mCommitted.view)
                ++tips[tip];
        for (auto const& [tip, senders] : tips)
        {
            auto b = block(tip.hash);
            if (!b || b->view != tip.view)
                continue;
            while (b && b->view > mCommitted.view)
            {
                ancestors[Pair{b->view, b->hash}] += senders;
                auto parent = block(b->parent);
                if (!parent || parent->view >= b->view)
                    break;
                b = std::move(parent);
            }
        }
        for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it)
            if (it->second >= mF + 1 && commitChain(it->first))
                return true;
        return false;
    }
    void
    drive()
    {
        if (mRunning || !mStarted)
            return;
        mRunning = true;
        try
        {
            for (;;)
            {
                while (!mInbox.empty())
                {
                    auto incoming = std::move(mInbox.front());
                    mInbox.pop_front();
                    process(incoming.first, incoming.second);
                }
                bool changed = false;
                for (auto& view : mViews)
                {
                    if (!view.first)
                        continue; // genesis is already prepared
                    if (!mFastPathOnly)
                        changed |= collectionRules(view.first, view.second);
                    changed |= proposalRules(view.first, view.second);
                    changed |= votingRules(view.first, view.second);
                }
                if (!mFastPathOnly)
                {
                    changed |= catchUp();
                    if (mNewPool && mReady.size() >= mQuorum)
                    {
                        installPool();
                        continue;
                    }
                    wishPastUnavailableLeader();
                }
                if (mPrepared.view == mView &&
                    (mView == 0 || mCommitted.view >= mView - 1))
                {
                    requestNext();
                    changed = true;
                }
                if (!changed && mInbox.empty())
                    break;
            }
        }
        catch (...)
        {
            mRunning = false;
            throw;
        }
        mRunning = false;
    }

  public:
    ShabdizConsensus(Node self, std::vector<Node> members, Hash genesis,
                     ReadBlock read, WriteBlock write, Digest digest,
                     TakeData takeData, ValidateData validate,
                     bool keepPrepareHistory = false,
                     bool fastPathOnly = false, bool preparedPipeline = true)
        : mSelf(self)
        , mMembers(std::move(members))
        , mGenesis(genesis)
        , mPrepared{0, genesis}
        , mCommitted{0, genesis}
        , mRead(std::move(read))
        , mWrite(std::move(write))
        , mDigest(std::move(digest))
        , mTakeData(std::move(takeData))
        , mValidate(std::move(validate))
        , mKeepPrepareHistory(keepPrepareHistory)
        , mFastPathOnly(fastPathOnly)
        , mPreparedPipeline(preparedPipeline)
    {
        std::sort(mMembers.begin(), mMembers.end());
        if (mMembers.size() < 4 ||
            std::adjacent_find(mMembers.begin(), mMembers.end()) !=
                mMembers.end() ||
            !member(mSelf))
            throw std::invalid_argument("Invalid Shabdiz membership");
        if (mMembers.size() > 256)
            throw std::invalid_argument("Shabdiz supports up to 256 members");
        mLeaders = mMembers;
        mDesiredPool.assign(1, '\0');
        mF = (mMembers.size() - 1) / 3;
        // n-f equals 2f+1 for the paper's n=3f+1. For larger memberships,
        // it preserves quorum intersection >= f+1 and availability with f
        // absent.
        mQuorum = mMembers.size() - mF;
        mPS.insert(mPrepared);
        if (!mFastPathOnly)
            for (auto const& n : mMembers)
                mReports[n] = mCommitted;
        mViews[0].prepareSent = genesis;
    }
    Node const&
    leader(View v) const
    {
        return mLeaders[(v > mEpoch ? v - mEpoch - 1 : 0) % mLeaders.size()];
    }
    Node const&
    workLeader() const
    {
        return leader(nextEligibleView(mView));
    }
    bool
    votedForCurrentProposal() const
    {
        return mView && mViews.at(mView).prepareSent.has_value();
    }
    // A transport hint only. Recovery or a skipped leader can select a
    // different parent, so leave pending input eligible in those views.
    std::optional<Hash>
    fastProposalParent() const
    {
        auto it = mViews.find(mView);
        if (it == mViews.end() || it->second.collectSent || it->second.sendSent ||
            nextEligibleView(mView) != mView ||
            !fastParentReady(mView, it->second) || !mayExtendPrepared())
            return {};
        return mPrepared.hash;
    }
    // Payload-routing hint after accepting a fast proposal. The successor
    // still needs to enter its own view and satisfy its normal proposal rules.
    std::optional<Hash>
    votedParentForSuccessor() const
    {
        if (!mView || mView == std::numeric_limits<View>::max() ||
            mNewPool || mProposePool || !mUnavailableLeaders.empty() ||
            mHighestWish > mView || mForceSlow || inCollectionWindow(mView + 1))
            return {};
        auto const& state = mViews.at(mView);
        if (state.forceSlow || state.collectSent || state.sendSent || !state.votedFastData)
            return {};
        return state.prepareSent;
    }
    bool
    setUnavailableLeaders(std::set<Node> unavailable)
    {
        if (mFastPathOnly)
            return false;
        // Require a connected voting quorum before accelerating rotation.
        // If connectivity drops below this, use the ordinary synchronizer.
        if (unavailable.size() > mF || unavailable.count(mSelf) ||
            std::any_of(unavailable.begin(), unavailable.end(),
                        [&](Node const& node) { return !member(node); }))
            unavailable.clear();
        for (auto const& n : mExcluded)
            unavailable.erase(n);
        if (mUnavailableLeaders == unavailable)
            return false;
        mUnavailableLeaders = std::move(unavailable);
        mDesiredPool = poolPayload(mUnavailableLeaders);
        reportPool();
        drive();
        return true;
    }
    std::set<Node> const&
    unavailableLeaders() const
    {
        return mUnavailableLeaders;
    }
    static bool isLeaderPoolBlock(std::string const& data)
    {
        return !data.empty() && data.front() == '\0';
    }
    View leaderEpoch() const { return mEpoch; }
    size_t proposerCount() const { return mLeaders.size(); }
    std::set<Node> const& excludedProposers() const { return mExcluded; }
    void
    start()
    {
        mStarted = true;
        drive();
    }
    void
    setMemoryExperiment(MemoryExperiment mode, View start, View period, View length)
    {
        if (!start || !length || length >= period || mStarted)
            throw std::invalid_argument("Invalid Shabdiz memory experiment schedule");
        mMemoryExperiment = mode;
        mMemoryStart = start;
        mMemoryPeriod = period;
        mMemoryLength = length;
    }
    bool memoryExperimentEnabled() const { return mMemoryExperiment != MemoryExperiment::None; }
    uint64_t droppedVotes() const { return mDroppedVotes; }
    uint64_t skippedPrunes() const { return mSkippedPrunes; }
    void
    receive(Node const& sender, Message const& m)
    {
        if (member(sender))
        {
            // Classify incoming peer votes by their own view, including late and
            // future deliveries. Locally emitted votes go directly to mInbox.
            if (mMemoryExperiment == MemoryExperiment::DropVotes &&
                (m.kind == Kind::Prepare || m.kind == Kind::Commit) &&
                !(sender == mSelf) && inMemoryWindow(m.view))
            {
                ++mDroppedVotes;
                return;
            }
            mInbox.emplace_back(sender, m);
            drive();
        }
    }
    void
    workAvailable()
    {
        drive();
    }
    void
    timeout()
    {
        if (mFastPathOnly)
            return;
        if (mConfirmed == std::numeric_limits<View>::max())
            return;
        mHighestWish = std::max(mHighestWish, mConfirmed + 1);
        emit(message(Kind::Wish, mHighestWish));
        drive();
    }
    // Retry only durable reports and unavailable blocks, not old consensus
    // votes. WISH retransmission after timer expiry is driven by the adapter.
    void
    retransmit()
    {
        if (mNewPool)
            emit(message(Kind::PoolReady, mNewPool->view, mCommitted));
        if (!mFastPathOnly && !mUnavailableLeaders.empty())
            reportPool();
        if (!mFastPathOnly && mCommitted.view)
            emit(message(Kind::Committed, 0, mCommitted));
        for (auto const& h : mMissing)
            emit(message(Kind::GetBlock, 0, Pair{0, h}));
        drive();
    }
    // A common view interval lets rotating leaders run the same intervention
    // even when replicas start at different wall-clock times.
    void
    setCollectionWindow(View first, View count)
    {
        if (!mFastPathOnly)
        {
            mWindowFirst = first;
            mWindowCount = count;
        }
    }
    bool
    inCollectionWindow(View v) const
    {
        return mWindowFirst && v >= mWindowFirst && v - mWindowFirst < mWindowCount;
    }
    void
    forceSlowViews(size_t count)
    {
        if (!mFastPathOnly)
            mForceSlow = count;
    }
    std::vector<Outgoing>
    takeOutgoing()
    {
        auto out = std::move(mOutgoing);
        mOutgoing.clear();
        return out;
    }
    std::vector<Block>
    takeExecuted()
    {
        auto out = std::move(mExecuted);
        mExecuted.clear();
        return out;
    }
    View
    view() const
    {
        return mView;
    }
    View
    oldestOpenView() const
    {
        return mOpen;
    }
    View
    confirmedView() const
    {
        return mConfirmed;
    }
    uint64_t
    timerGeneration() const
    {
        return mTimerGeneration;
    }
    Pair
    prepared() const
    {
        return mPrepared;
    }
    Pair
    committed() const
    {
        return mCommitted;
    }
    size_t
    quorum() const
    {
        return mQuorum;
    }
    size_t
    retainedViews() const
    {
        return mViews.size();
    }
    size_t
    prepareHistorySize() const
    {
        return mPS.size();
    }
};
} // namespace stellar
