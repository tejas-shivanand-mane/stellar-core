// Copyright 2026 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#include "crypto/SHA.h"
#include "lib/util/finally.h"
#include "main/Application.h"
#include "main/Config.h"
#include "overlay/OverlayManagerImpl.h"
#include "overlay/ShabdizArchive.h"
#include "overlay/ShabdizBatch.h"
#include "overlay/ShabdizConsensus.h"
#include "overlay/ShabdizTimeout.h"
#include "overlay/ShabdizVoteWire.h"
#include "overlay/experiments/ExperimentState.h"
#include "overlay/experiments/ClientOpWindow.h"
#include "overlay/experiments/BlockProfile.h"
#include "scp/LocalNode.h"
#include "util/Logging.h"
#include "xdrpp/marshal.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>

namespace stellar
{
using namespace experiment;
using PaperShabdiz = ShabdizConsensus<NodeID, Hash>;
namespace
{
constexpr uint32_t WIRE_VERSION = 2; // epoch-scoped consensus messages
constexpr uint32_t WORK_BATCH = 100;
constexpr size_t BLOCK_CACHE_SIZE = ShabdizArchive::Options{}.memoryBlocks;
using Clock = std::chrono::steady_clock;
// Each replica is a separate process. Include startup and peer discovery in
// elapsed server time; the existing Shabdiz tick checks this clock.
auto const nodeStartedAt = Clock::now();

int64_t
unixMicros()
{
    auto epoch = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(epoch).count();
}

// Only the main thread records events. Delay formatting and file I/O until
// after the sample, and bound memory even if the event rate exceeds capacity.
struct ShabdizTrace
{
    static constexpr size_t MAX_EVENTS = 131072;
    struct Event
    {
        int64_t unixUs, dispatchUs, handlerUs, batchReadyUnixUs;
        char const* stage;
        uint32_t kind;
        uint64_t view, localView, prepared, committed;
        Hash hash;
        NodeID peer;
    };
    Clock::time_point anchor{}, start{}, end{};
    int64_t anchorUnixUs = 0;
    size_t dropped = 0;
    std::vector<Event> events;

    void arm()
    {
        if (anchor != Clock::time_point{})
            return;
        anchor = Clock::now();
        anchorUnixUs = unixMicros();
        start = anchor + std::chrono::seconds(SHABDIZ_TRACE_AFTER_SEC);
        end = start + std::chrono::seconds(5);
        events.reserve(MAX_EVENTS);
    }

    static int64_t micros(Clock::duration d)
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
    }

    void record(PaperShabdiz const& engine, char const* stage, uint32_t kind,
                uint64_t view, Hash const& hash, NodeID const& peer,
                Clock::time_point ready = {}, Clock::time_point handler = {},
                Clock::time_point batchReady = {})
    {
        auto now = Clock::now();
        if (now < start || now >= end)
            return;
        if (events.size() == MAX_EVENTS)
        {
            ++dropped;
            return;
        }
        auto dispatchUs = ready == Clock::time_point{} ? -1 : micros(handler - ready);
        auto handlerUs = handler == Clock::time_point{} ? -1 : micros(now - handler);
        auto batchUs = batchReady == Clock::time_point{} ? -1 : anchorUnixUs + micros(batchReady - anchor);
        events.push_back({anchorUnixUs + micros(now - anchor), dispatchUs, handlerUs, batchUs,
                          stage, kind, view, engine.view(), engine.prepared().view,
                          engine.committed().view, hash, peer});
    }

    void write(Config const& cfg) const
    {
        auto path = std::filesystem::path(cfg.LOG_FILE_PATH).parent_path() / "shabdiz-trace.tsv";
        std::ofstream file(path);
        file << "# self=" << cfg.toStrKey(cfg.NODE_SEED.getPublicKey(), true)
             << " start_us=" << anchorUnixUs + micros(start - anchor)
             << " end_us=" << anchorUnixUs + micros(end - anchor)
             << " events=" << events.size() << " dropped=" << dropped << '\n';
        file << "unix_us\tstage\tkind\tview\thash\tpeer\tlocal_view\tprepared\tcommitted"
                "\tdispatch_us\thandler_us\tbatch_ready_unix_us\n";
        for (auto const& e : events)
            file << e.unixUs << '\t' << e.stage << '\t' << e.kind << '\t' << e.view << '\t'
                 << binToHex(e.hash) << '\t' << cfg.toStrKey(e.peer, true) << '\t'
                 << e.localView << '\t' << e.prepared << '\t' << e.committed << '\t'
                 << e.dispatchUs << '\t' << e.handlerUs << '\t' << e.batchReadyUnixUs << '\n';
        file.close();
        if (!file)
            CLOG_WARNING(Overlay, "[SHABDIZ TRACE] write failed: {}", path.string());
    }
};

Hash
blockDigest(uint64_t view, Hash const& parent, std::string const& data)
{
    // Domain-separated, canonical commitment to ALL block fields.
    return sha256(xdr::xdr_to_opaque(xdr::xstring<>("shabdiz-block-v1"), view,
                                     parent, xdr::xstring<90000>(data)));
}

ShabdizPacket
encode(PaperShabdiz::Message const& m)
{
    ShabdizPacket p{};
    p.wireVersion = WIRE_VERSION;
    p.kind = static_cast<uint32_t>(m.kind);
    p.view = m.view;
    p.blockView = m.value.view;
    p.blockHash = m.value.hash;
    p.origin = m.origin;
    p.dependencies.assign(m.dependencies.begin(), m.dependencies.end());
    p.selected.assign(m.selected.begin(), m.selected.end());
    p.hasBlock = m.block.has_value();
    if (m.block)
    {
        p.parentHash = m.block->parent;
        p.data = m.block->data;
    }
    return p;
}

PaperShabdiz::Message
decode(ShabdizPacket const& p)
{
    PaperShabdiz::Message m;
    m.kind = static_cast<PaperShabdiz::Kind>(p.kind);
    m.view = p.view;
    m.value = {p.blockView, p.blockHash};
    m.origin = p.origin;
    m.dependencies.assign(p.dependencies.begin(), p.dependencies.end());
    m.selected.assign(p.selected.begin(), p.selected.end());
    if (p.hasBlock)
        m.block = PaperShabdiz::Block{p.blockView, p.blockHash, p.parentHash,
                                      std::string(p.data)};
    return m;
}

std::shared_ptr<StellarMessage>
wireMessage(ShabdizPacket const& p)
{
    auto bytes = xdr::xdr_to_opaque(p);
    if (bytes.size() > 100000)
        throw std::runtime_error("Shabdiz packet exceeds the overlay envelope");
    auto msg = std::make_shared<StellarMessage>();
    msg->type(CUSTOM_MESSAGE);
    auto& cm = msg->customMessage();
    cm.msgType = CUSTOM_SHABDIZ_PAPER;
    cm.vp = shabdiz_wire::COMPACT_VERSION;
    cm.view = p.view;
    cm.blockHash = p.blockHash;
    cm.data.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    return msg;
}
}

struct ShabdizRuntime
{
    NodeID self;
    std::set<NodeID> members, observedConnected;
    std::unique_ptr<PaperShabdiz> engine;
    std::unique_ptr<ShabdizTrace> trace;
    // Bound both block and execution-marker history independently of recovery mode.
    ShabdizArchive archive{std::filesystem::path{},
                           ShabdizArchive::Options{true, BLOCK_CACHE_SIZE}};
    std::map<Hash, ShabdizBatch> parsed;
    std::deque<Hash> parsedOrder;
    std::map<Hash, PaperShabdiz::Block> cache;
    std::deque<Hash> cacheOrder;
    std::map<Hash, std::string> work;
    std::deque<Hash> workOrder;
    std::map<Hash, std::vector<ClientAck>> localAcks;
    std::map<Hash, std::set<NodeID>> forwardedTo;
    Hash applied{};
    int64_t profilePreviousExecutionUs = 0;
    bool started = false, timerArmed = false, forced = false, pumping = false;
    uint64_t generation = 0, forwardedView = 0, forwardedEpoch = 0;
    std::optional<Hash> forwardedFastParent, lastVotedParent;
    uint64_t workSends = 0, workPayloadBytes = 0, workAheadSends = 0;
    uint64_t timingView = 0, timingPrepared = 0;
    Clock::time_point eligibleAt{};
    uint64_t fastProposals = 0, slowProposals = 0, collects = 0, wishes = 0;
    bool newWork = false, retryWork = false;
    Clock::time_point deadline, retry;
    uint64_t timedFirstView = 0, timedCollects = 0, timedProposals = 0;
    int64_t armedAtUs = 0, firstCollectUs = 0, lastProposalUs = 0;

    ShabdizBatch const*
    batch(std::string const& data, Hash const& id)
    {
        auto it = parsed.find(id);
        if (it != parsed.end())
            return &it->second;
        auto result = parseShabdizBatch(data, SERVER_BATCH_SIZE);
        if (!result)
            return nullptr;
        if (CLIENT_OP_WINDOW && !clientOpGroup(data, SERVER_BATCH_SIZE))
            return nullptr;
        it = parsed.emplace(id, std::move(*result)).first;
        parsedOrder.push_back(id);
        while (parsed.size() > BLOCK_CACHE_SIZE)
        {
            parsed.erase(parsedOrder.front());
            parsedOrder.pop_front();
        }
        return &it->second;
    }
    void
    remember(PaperShabdiz::Block const& b)
    {
        // This typed FIFO is the block store used by GetBlock as well as
        // voting. The memory-only archive keeps execution markers separately.
        if (cache.try_emplace(b.hash, b).second)
            cacheOrder.push_back(b.hash);
        while (cache.size() > BLOCK_CACHE_SIZE)
        {
            cache.erase(cacheOrder.front());
            cacheOrder.pop_front();
        }
    }
    std::optional<PaperShabdiz::Block>
    read(Hash const& h)
    {
        auto it = cache.find(h);
        if (it != cache.end())
            return it->second;
        return {};
    }
    bool
    executed(Hash const& h)
    {
        return archive.contains("e-" + binToHex(h));
    }
    bool
    addWork(Hash const& id, std::string const& data)
    {
        if (executed(id))
            return false;
        if (work.emplace(id, data).second)
        {
            workOrder.push_back(id);
            return true;
        }
        return false;
    }
    decltype(work)::const_iterator
    nextWork(Hash parent, bool localOnly) const
    {
        // Exclude batches already on the proposed ancestry, including blocks
        // committed by the engine but not yet applied by the adapter.
        if (work.empty())
            return work.end();
        std::set<Hash> onBranch;
        while (parent != applied)
        {
            auto it = cache.find(parent);
            if (it == cache.end())
                return work.end();
            onBranch.insert(sha256(it->second.data));
            parent = it->second.parent;
        }
        for (auto const& id : workOrder)
        {
            auto it = work.find(id);
            if (it != work.end() && (!localOnly || localAcks.count(id)) && !onBranch.count(id))
                return it;
        }
        return work.end();
    }
    std::optional<std::string>
    nextData(Hash const& parent)
    {
        if (CLIENT_OP_WINDOW && engine->view() % 17 == 0 &&
            timingView != engine->view() && engine->fastProposalParent() == parent)
        {
            timingView = engine->view();
            eligibleAt = Clock::now();
        }
        auto it = nextWork(parent, false);
        if (it == work.end())
            return {};
        if (trace)
            trace->record(*engine, "select", WORK_BATCH, engine->view(), it->first, self);
        return it->second;
    }
};

bool
OverlayManagerImpl::paperShabdizEnabled() const
{
    return !ITHS_MODE && !PBFT_MODE && !ENABLE_SCP_TRACKING && !TETRABFT_MODE &&
           !SIMPLE_IT_MODE && !FORGET_IT_MODE;
}

void
OverlayManagerImpl::initializePaperShabdiz()
{
    if (mPaperShabdiz || !paperShabdizEnabled())
        return;
    auto r = std::make_shared<ShabdizRuntime>();
    auto const& cfg = mApp.getConfig();
    r->self = cfg.NODE_SEED.getPublicKey();
    r->members.insert(r->self);
    LocalNode::forAllNodes(cfg.QUORUM_SET, [&](NodeID const& id) {
        r->members.insert(id);
        return true;
    });
    if (r->members.size() < 4 || r->members.size() > 256)
        throw std::invalid_argument("Shabdiz requires 4..256 fixed members");
    if (LOCAL_BLOCK_PROFILE)
        blockProfile::startNodeProfile(cfg.SEND_CUSTOM_MESSAGE, cfg.toStrKey(r->self, true));
    if (SHABDIZ_TRACE_AFTER_SEC)
        r->trace = std::make_unique<ShabdizTrace>();
    auto raw = r.get();
    r->engine = std::make_unique<PaperShabdiz>(
        r->self, std::vector<NodeID>(r->members.begin(), r->members.end()),
        Hash{}, [raw](Hash const& h) { return raw->read(h); },
        [raw](PaperShabdiz::Block const& b) { raw->remember(b); }, blockDigest,
        [raw](Hash const& h) { return raw->nextData(h); },
        [raw](std::string const& data) {
            return raw->batch(data, sha256(data)) != nullptr;
        },
        NonPrune_MODE, SHABDIZ_FAST_PATH_ONLY);
    if (SHABDIZ_MEMORY_MODE != "none")
    {
        using Mode = PaperShabdiz::MemoryExperiment;
        auto mode = SHABDIZ_MEMORY_MODE == "drop_votes" ? Mode::DropVotes : Mode::PausePruning;
        r->engine->setMemoryExperiment(mode, memoryWindowStart(), memoryWindowPeriod(),
                                       memoryWindowLength());
    }
    if (COLLECTION_START_VIEW)
        r->engine->setCollectionWindow(COLLECTION_START_VIEW, MAX_COLLECT_ATTEMPTS);
    CLOG_INFO(Overlay,
              "[SHABDIZ CONFIG] members={} quorum={} leader=round-robin skip_disconnected={} "
              "prepared_pipeline=true fast_path_only={} archive=none "
              "archive_format=memory_only archive_batch_blocks=0 "
              "archive_memory_blocks={} forward_ahead={}",
              r->members.size(), r->engine->quorum(), !SHABDIZ_FAST_PATH_ONLY,
              SHABDIZ_FAST_PATH_ONLY, BLOCK_CACHE_SIZE, SHABDIZ_FORWARD_AHEAD);
    if (CLIENT_OP_WINDOW)
    {
        if (currentWorkload != WORKLOAD_W)
            throw std::invalid_argument("Shabdiz operation delivery requires WORKLOAD_W");
        CLOG_INFO(Overlay, "[SHABDIZ OP DELIVERY] mode={} port={} ack_node={}",
                  CLIENT_OP_DELIVERY, CLIENT_PORT, cfg.SEND_CUSTOM_MESSAGE);
    }
    if (cfg.SEND_CUSTOM_MESSAGE)
    {
        // Join a delayed commit's view to its configured validator name.
        for (size_t slot = 1; slot <= r->members.size(); ++slot)
            CLOG_INFO(Overlay, "[SHABDIZ LEADER] slot={} node={}", slot,
                      cfg.toShortString(r->engine->leader(slot)));
    }
    mPaperShabdiz = std::move(r);
    mPaperShabdizTimer = std::make_unique<VirtualTimer>(mApp);
}

void
OverlayManagerImpl::pumpPaperShabdiz()
{
    auto& r = *mPaperShabdiz;
    if (r.pumping || !r.started)
        return;
    r.pumping = true;
    auto reset = gsl::finally([&r]() { r.pumping = false; });
    if (CLIENT_OP_WINDOW && mApp.getConfig().SEND_CUSTOM_MESSAGE)
    {
        auto prepared = r.engine->prepared();
        if (prepared.view && prepared.view % 17 == 0 && r.timingPrepared != prepared.view)
        {
            r.timingPrepared = prepared.view;
            CLOG_INFO(Overlay, "[SHABDIZ OP PREPARED] view={} block={} unix_us={}",
                      prepared.view, binToHex(prepared.hash), unixMicros());
        }
    }
    std::vector<BlockKey> appliedAcks;
    for (;;)
    {
        auto executed = r.engine->takeExecuted();
        if (executed.empty())
            break;
        for (auto const& b : executed)
        {
            ingressProfile::WorkScope work("execute_block");
            if (PaperShabdiz::isLeaderPoolBlock(b.data))
            {
                r.applied = b.hash;
                CLOG_INFO(Overlay, "[SHABDIZ ROSTER COMMITTED] view={} removed={} quorum={}",
                          b.view, b.data.size() - 1, r.engine->quorum());
                continue;
            }
            if (r.trace)
            {
                r.trace->arm();
                r.trace->record(*r.engine, "execute", static_cast<uint32_t>(PaperShabdiz::Kind::Commit),
                                b.view, b.hash, r.self);
            }
            auto id = sha256(b.data);
            size_t appliedTxns = 0;
            // The client request sequence also covers late replays beyond the block cache.
            auto group = CLIENT_OP_WINDOW ? std::stoull(b.data) / SERVER_BATCH_SIZE : 0;
            bool executed = CLIENT_OP_WINDOW ? clientOpWindow().executed(group) : r.executed(id);
            if (!executed)
            {
                auto batch = r.batch(b.data, id);
                if (!batch)
                    throw std::runtime_error("Invalid committed Shabdiz batch");
                applyExperimentBatch(*batch, g_kvStore);
                appliedTxns = batch->size();
                if (LOCAL_BLOCK_PROFILE && appliedTxns && mApp.getConfig().SEND_CUSTOM_MESSAGE)
                    blockProfile::executed(id, b.view, r.profilePreviousExecutionUs);
                r.archive.put("e-" + binToHex(id), {});
                if (CLIENT_OP_WINDOW)
                {
                    // Every replica constructs a group from consecutive request IDs.
                    auto pending = clientOpWindow().finish(group);
                    if (!pending.empty())
                        r.localAcks[id] = std::move(pending);
                }
                auto acks = r.localAcks.find(id);
                if (acks != r.localAcks.end())
                {
                    auto key = BlockKey{b.view, b.hash};
                    g_blockClientAcks[key] = std::move(acks->second);
                    r.localAcks.erase(acks);
                    appliedAcks.push_back(key);
                }
            }
            r.work.erase(id);
            r.forwardedTo.erase(id);
            r.applied = b.hash;
            CLOG_INFO(
                Overlay,
                "[FAST COMMITTED] block={} view={} txns={} currentView={}",
                hexAbbrev(b.hash), b.view, appliedTxns, r.engine->view());
        }
        // Remove all executed IDs, not only the head: leaders may consume work
        // in different arrival orders during recovery.
        r.workOrder.erase(
            std::remove_if(r.workOrder.begin(), r.workOrder.end(),
                           [&](Hash const& h) { return !r.work.count(h); }),
            r.workOrder.end());
        r.engine->workAvailable();
    }
    auto outgoing = r.engine->takeOutgoing();
    if (r.forwardedEpoch != r.engine->leaderEpoch())
    {
        std::string excluded;
        for (auto const& id : r.engine->excludedProposers())
        {
            if (!excluded.empty())
                excluded += ",";
            excluded += mApp.getConfig().toShortString(id);
        }
        CLOG_INFO(Overlay, "[SHABDIZ LEADER POOL] epoch={} eligible={} excluded={} quorum={}",
                  r.engine->leaderEpoch(), r.engine->proposerCount(), excluded, r.engine->quorum());
    }
    // Forward-ahead assigns one batch to each known fast proposer, even if
    // more batches are queued for later rotations.
    bool hasLocalWork = !CLIENT_OP_BROADCAST && !r.localAcks.empty();
    bool targetFastLeader = hasLocalWork &&
                            (SHABDIZ_FORWARD_AHEAD || r.localAcks.size() <= 2);
    auto parent = targetFastLeader ? r.engine->fastProposalParent() : std::nullopt;
    // Collection can open in the same view. Reconsider a skipped batch as
    // soon as the fast parent changes, even without new client input.
    auto votedParent = SHABDIZ_FORWARD_AHEAD && hasLocalWork
                           ? r.engine->votedParentForSuccessor() : std::nullopt;
    bool forwardWork = r.forwardedFastParent != parent || r.lastVotedParent != votedParent ||
                       r.newWork || r.forwardedView != r.engine->view() ||
                       r.forwardedEpoch != r.engine->leaderEpoch();
    // Building the merged peer map copies one entry per connection. Most
    // individual votes need neither a broadcast nor any client forwarding.
    std::map<NodeID, Peer::pointer> peers;
    if (!outgoing.empty() || (forwardWork && hasLocalWork))
        peers = getAuthenticatedPeers();
    for (auto const& out : outgoing)
    {
        ingressProfile::WorkScope work("send_consensus");
        r.fastProposals += out.message.kind == PaperShabdiz::Kind::FastProposal;
        r.slowProposals += out.message.kind == PaperShabdiz::Kind::SlowProposal;
        r.collects += out.message.kind == PaperShabdiz::Kind::Collect;
        r.wishes += out.message.kind == PaperShabdiz::Kind::Wish;
        if (r.timedFirstView && r.engine->inCollectionWindow(out.message.view))
        {
            if (out.message.kind == PaperShabdiz::Kind::Collect && ++r.timedCollects == 1)
                r.firstCollectUs = unixMicros();
            if (out.message.kind == PaperShabdiz::Kind::SlowProposal)
            {
                ++r.timedProposals;
                r.lastProposalUs = unixMicros();
            }
        }
        if (COLLECTION_START_VIEW &&
            (out.message.kind == PaperShabdiz::Kind::Collect ||
             out.message.kind == PaperShabdiz::Kind::SlowProposal) &&
            r.engine->inCollectionWindow(out.message.view))
        {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            CLOG_INFO(Overlay,
                      "[SHABDIZ COLLECTION ROUND] view={} phase={} unix_us={}",
                      out.message.view,
                      out.message.kind == PaperShabdiz::Kind::Collect ? "collect" : "proposal",
                      std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        }
        if (CLIENT_OP_WINDOW && out.message.kind == PaperShabdiz::Kind::FastProposal &&
            r.timingView == out.message.view)
        {
            auto wait = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - r.eligibleAt);
            CLOG_INFO(Overlay, "[SHABDIZ OP PROPOSAL] view={} block={} unix_us={} eligible_wait_us={}",
                      out.message.view, binToHex(out.message.value.hash), unixMicros(), wait.count());
        }
        std::optional<Hash> profileBatch;
        Clock::time_point proposalAt{};
        if (LOCAL_BLOCK_PROFILE)
        {
            bool proposal = out.message.kind == PaperShabdiz::Kind::FastProposal;
            bool quorum = out.message.kind == PaperShabdiz::Kind::Commit &&
                          mApp.getConfig().SEND_CUSTOM_MESSAGE;
            if (proposal || quorum)
            {
                auto block = r.cache.find(out.message.value.hash);
                if (block != r.cache.end())
                {
                    auto id = sha256(block->second.data);
                    if (blockProfile::sampled(id))
                    {
                        if (proposal)
                        {
                            profileBatch = id;
                            proposalAt = Clock::now();
                        }
                        else
                            blockProfile::record("quorum", id, out.message.view);
                    }
                }
            }
        }
        bool vote = shabdiz_wire::isVote(out.message.kind);
        std::shared_ptr<StellarMessage> full, compact;
        // Share each encoding across its recipients. Authentication still
        // identifies the sender of each vote, including on a reconnected link.
        for (auto const& [id, peer] : peers)
        {
            if (!r.members.count(id) || (out.to && !(*out.to == id)))
                continue;
            bool useCompact = vote && peer->supportsShabdizCompactVotes;
            if (useCompact)
            {
                if (!compact)
                    compact = shabdiz_wire::compactVote(out.message);
            }
            else
            {
                if (!full)
                {
                    full = wireMessage(encode(out.message));
                    full->customMessage().dependencyVp = out.message.epoch;
                }
            }
            if (r.trace)
                r.trace->record(*r.engine, "enqueue", static_cast<uint32_t>(out.message.kind),
                                out.message.view, out.message.value.hash, id);
            auto profile = profileBatch
                               ? blockProfile::proposalSend(*profileBatch, out.message.view, id)
                               : nullptr;
            peer->sendMessage(useCompact ? compact : full, true, std::move(profile));
        }
        if (profileBatch)
            blockProfile::record("propose", *profileBatch, out.message.view, proposalAt, 0, "-",
                                 int(out.message.view > r.engine->committed().view + 1));
    }
    if (r.timedFirstView && r.engine->committed().view >= r.timedFirstView + MAX_COLLECT_ATTEMPTS)
    {
        // One summary per replica after the window, including replicas that
        // did not lead any views. No per-round logging on the timed path.
        CLOG_INFO(Overlay,
                  "[SHABDIZ TIMED COLLECTION] delay={} first={} rounds={} collects={} proposals={} "
                  "armed_us={} first_us={} last_us={} committed={}",
                  FORCE_COLLECT_AFTER_SEC, r.timedFirstView, MAX_COLLECT_ATTEMPTS,
                  r.timedCollects, r.timedProposals, r.armedAtUs, r.firstCollectUs,
                  r.lastProposalUs, r.engine->committed().view);
        r.timedFirstView = 0;
    }
    // Client ingress is transport, not an extra all-to-all consensus phase.
    // Forward to the next eligible proposer; it can buffer the work while
    // the quorum skips a disconnected slot. Retry on view changes or the retry tick.
    // The leader's paper proposal supplies the batch to all other replicas.
    if (forwardWork)
    {
        ingressProfile::WorkScope work("select_or_forward_work");
        r.newWork = false;
        r.forwardedFastParent = parent;
        r.lastVotedParent = votedParent;
        r.forwardedView = r.engine->view();
        r.forwardedEpoch = r.engine->leaderEpoch();
        auto sendBatch = [&](auto const& peer, auto const& batch, bool retry, bool ahead) {
            auto const& [id, data] = *batch;
            auto& sent = r.forwardedTo[id];
            if (!retry && sent.count(peer->first))
                return;
            ingressProfile::WorkScope work("forward_client_work");
            ShabdizPacket p{};
            p.wireVersion = WIRE_VERSION;
            p.kind = WORK_BATCH;
            p.blockHash = id;
            p.data = data;
            p.origin = r.self;
            auto msg = wireMessage(p);
            if (r.trace)
                r.trace->record(*r.engine, "enqueue", WORK_BATCH, 0, id, peer->first);
            if (blockProfile::sampled(id))
                blockProfile::record("send", id, 0, Clock::now(), 0,
                                     mApp.getConfig().toStrKey(peer->first, true));
            peer->second->sendMessage(std::move(msg));
            ++r.workSends;
            r.workAheadSends += ahead;
            r.workPayloadBytes += data.size();
            sent.insert(peer->first);
        };
        auto const& leader = r.engine->workLeader();
        auto peer = peers.find(leader);
        bool fast = parent.has_value() && !r.retryWork;
        // A voted fast block can already be prepared while this view waits
        // for its predecessor to commit. Its leader already has its payload.
        bool currentHasProposal =
            !r.retryWork && (votedParent || (parent && r.engine->votedForCurrentProposal()));
        if (!(leader == r.self) && peer != peers.end() && hasLocalWork && !currentHasProposal)
        {
            // A fast proposer needs one new batch. Its prepared parent may
            // still be awaiting an ACK. Keep that batch and any later work at
            // ingress for rotation. Fall back to ordinary forwarding on a
            // missing parent, during collection, or on the periodic retry.
            auto block = parent ? r.cache.find(*parent) : r.cache.end();
            bool singleBatch = fast && (*parent == r.applied || block != r.cache.end());
            auto selected = r.workOrder.end();
            if (singleBatch)
                selected = std::find_if(r.workOrder.begin(), r.workOrder.end(),
                    [&](Hash const& id) {
                        auto it = r.work.find(id);
                        return it != r.work.end() && r.localAcks.count(id) &&
                               (block == r.cache.end() || it->second != block->second.data);
                    });
            for (auto const& ack : r.localAcks)
            {
                auto const& id = ack.first;
                if (singleBatch && (selected == r.workOrder.end() || *selected != id))
                    continue;
                auto it = r.work.find(id);
                if (it == r.work.end())
                    continue;
                sendBatch(peer, it, r.retryWork, false);
            }
        }
        if (votedParent && !r.retryWork)
        {
            auto const& successor = r.engine->leader(r.engine->view() + 1);
            auto dest = peers.find(successor);
            if (!(successor == r.self) && dest != peers.end())
            {
                auto batch = r.nextWork(*votedParent, true);
                if (batch != r.work.end())
                    sendBatch(dest, batch, false, true);
            }
        }
        r.retryWork = false;
    }
    // Queue authorized consensus traffic and forward pending work before
    // writing client sockets. Every block in appliedAcks was executed above.
    for (auto const& key : appliedAcks)
        ackClientBatchesForBlock(key.view, key.blockHash);
    if (!SHABDIZ_FAST_PATH_ONLY && r.generation != r.engine->timerGeneration())
    {
        r.generation = r.engine->timerGeneration();
        r.deadline = Clock::now() + shabdizViewTimeout(r.engine->confirmedView());
    }
}

void
OverlayManagerImpl::tickPaperShabdiz()
{
    ingressProfile::WorkScope work("protocol_tick");
    if (!paperShabdizEnabled() || mShuttingDown)
        return;
    initializePaperShabdiz();
    auto& r = *mPaperShabdiz;
    if (r.trace && r.trace->end != Clock::time_point{} && Clock::now() >= r.trace->end)
    {
        r.trace->write(mApp.getConfig());
        r.trace.reset();
    }
    if (!r.timerArmed)
    {
        r.timerArmed = true;
        mPaperShabdizTimer->expires_from_now(std::chrono::milliseconds(100));
        mPaperShabdizTimer->async_wait(
            [this]() {
                mPaperShabdiz->timerArmed = false;
                tickPaperShabdiz();
            },
            VirtualTimer::onFailureNoop);
    }
    if (!r.started)
    {
        size_t connected = 1;
        for (auto const& peer : getAuthenticatedPeers())
            if (r.members.count(peer.first))
            {
                ++connected;
                r.observedConnected.insert(peer.first);
            }
        // A fast-only run cannot recover lost startup proposals/votes. Wait
        // for every configured member; the runner also checks all replicas
        // before admitting client work. Full-protocol availability is unchanged.
        auto required = SHABDIZ_FAST_PATH_ONLY ? r.members.size()
                                              : r.engine->quorum();
        if (connected < required)
            return;
        r.started = true;
        r.retry = Clock::now() + std::chrono::seconds(1);
        if ((mApp.getConfig().SEND_CUSTOM_MESSAGE || CLIENT_OP_BROADCAST) && !g_clientListenerActive)
            startClientListener(CLIENT_PORT);
        r.engine->start();
        CLOG_INFO(Overlay,
                  "Shabdiz started; fixed quorum connected, fast_path_only={}",
                  SHABDIZ_FAST_PATH_ONLY);
    }
    // SEND_CUSTOM_MESSAGE remains the client ingress selector, not leader(v).
    // Queue full batches locally for the routing decision in the pump.
    if ((mApp.getConfig().SEND_CUSTOM_MESSAGE || CLIENT_OP_BROADCAST) && g_clientListenerActive)
    {
        TransactionBatch batch;
        std::vector<ClientAck> acks;
        Clock::time_point filledAt;
        while (CLIENT_OP_WINDOW ? clientOpWindow().take(batch) :
               tryBuildServerBatch(batch, acks, (r.trace || LOCAL_BLOCK_PROFILE) ? &filledAt : nullptr))
        {
            auto data = batch.serialize();
            auto id = sha256(data);
            if (!r.batch(data, id))
                throw std::runtime_error("Invalid local Shabdiz batch");
            if (r.trace)
                r.trace->record(*r.engine, "batch_built", WORK_BATCH, 0, id, r.self, {}, {}, filledAt);
            if (!CLIENT_OP_WINDOW && blockProfile::sampled(id))
                blockProfile::record("ready", id, 0, filledAt);
            bool added = r.addWork(id, data);
            if (!added && CLIENT_OP_WINDOW)
                continue;
            // The ingress routing table also marks locally submitted work.
            // In the operation experiment the window owns ACKs until execution.
            if (mApp.getConfig().SEND_CUSTOM_MESSAGE)
            {
                auto& local = r.localAcks[id];
                local.insert(local.end(), acks.begin(), acks.end());
            }
            r.newWork = true;
        }
    }
    if (!COLLECTION_START_VIEW && !SHABDIZ_FAST_PATH_ONLY && !r.forced &&
        Clock::now() - nodeStartedAt >= std::chrono::seconds(FORCE_COLLECT_AFTER_SEC))
    {
        r.forced = true;
        r.armedAtUs = unixMicros();
        r.timedFirstView = r.engine->view() + 1;
        r.engine->setCollectionWindow(r.timedFirstView, MAX_COLLECT_ATTEMPTS);
    }
    r.engine->workAvailable();
    pumpPaperShabdiz();
    if (!SHABDIZ_FAST_PATH_ONLY && Clock::now() >= r.deadline)
    {
        CLOG_INFO(Overlay, "[SHABDIZ TIMEOUT] view={} confirmed={} leader={}",
                  r.engine->view(), r.engine->confirmedView(),
                  mApp.getConfig().toShortString(r.engine->leader(r.engine->view())));
        r.engine->timeout();
        // Once expired, resend the highest wish until confirmation/request
        // resets the timer, as in section 10.2.
        r.deadline = Clock::now() + std::chrono::seconds(1);
        pumpPaperShabdiz();
    }
    if (Clock::now() >= r.retry)
    {
        r.retry = Clock::now() + std::chrono::seconds(1);
        // Keep the notebook's memory-log format. Elements are PS entries;
        // archived application blocks are separate from consensus retention.
        CLOG_INFO(Overlay,
                  "OverlayManagerImpl tick; MEMORY RSS: {} MB, number of "
                  "elements: {}, view={} unix_us={} nonprune={}",
                  getRSS_MB(), r.engine->prepareHistorySize(), r.engine->view(),
                  unixMicros(), NonPrune_MODE);
        if (r.engine->memoryExperimentEnabled())
            CLOG_INFO(Overlay,
                      "[SHABDIZ MEMORY WINDOW] view={} mode={} dropped_votes={} skipped_prunes={} unix_us={}",
                      r.engine->view(), SHABDIZ_MEMORY_MODE,
                      r.engine->droppedVotes(), r.engine->skippedPrunes(), unixMicros());
        if (!SHABDIZ_FAST_PATH_ONLY)
        {
            // Read both authenticated maps without copying them. Refresh on
            // the retry tick, including while a crashed leader owns the view.
            auto const& inbound = getInboundAuthenticatedPeers();
            auto const& outbound = getOutboundAuthenticatedPeers();
            std::set<NodeID> unavailable;
            for (auto const& id : r.members)
            {
                if (id == r.self)
                    continue;
                if (inbound.count(id) || outbound.count(id))
                    r.observedConnected.insert(id);
                else if (r.observedConnected.count(id))
                    unavailable.insert(id);
            }
            // An initial connection still being established is not a crash.
            r.engine->setUnavailableLeaders(std::move(unavailable));
        }
        r.engine->retransmit();
        r.newWork = true;
        r.retryWork = true;
        CLOG_INFO(Overlay,
                  "[SHABDIZ STATE] view={} prepared={} committed={} fast={} "
                  "slow={} collects={} wishes={} work_sends={} work_payload_bytes={} work_ahead_sends={}",
                  r.engine->view(), r.engine->prepared().view,
                  r.engine->committed().view, r.fastProposals, r.slowProposals,
                  r.collects, r.wishes, r.workSends, r.workPayloadBytes, r.workAheadSends);
        auto archive = r.archive.stats();
        CLOG_INFO(
            Overlay,
            "[SHABDIZ ARCHIVE] pending_records={} pending_bytes={} "
            "peak_bytes={} transactions={} blocks={} raw_bytes={} "
            "stored_bytes={} waits={} wait_us={} max_wait_us={}",
            archive.pendingRecords, archive.pendingBytes, archive.peakBytes,
            archive.transactions, archive.blocksWritten, archive.rawBytes,
            archive.storedBytes, archive.waitCount, archive.waitMicros,
            archive.maxWaitMicros);
        pumpPaperShabdiz();
    }
}

void
OverlayManagerImpl::receivePaperShabdiz(CustomMessage const& cm, Peer& peer,
                                      Clock::time_point overlayReadyAt)
{
    auto handler = (SHABDIZ_TRACE_AFTER_SEC || (LOCAL_BLOCK_PROFILE && mApp.getConfig().SEND_CUSTOM_MESSAGE))
                       ? Clock::now() : Clock::time_point{};
    initializePaperShabdiz();
    auto& r = *mPaperShabdiz;
    auto const& sender = peer.getPeerID();
    if (!r.members.count(sender))
        return;
    ingressProfile::identify("shabdiz_other");
    if (cm.data.size() == shabdiz_wire::TAG_SIZE)
    {
        auto vote = shabdiz_wire::decodeVote(cm, sender);
        if (!vote)
            return;
        peer.supportsShabdizCompactVotes = true;
        ingressProfile::identify(vote->kind == PaperShabdiz::Kind::Prepare ? "prepare_vote" : "commit_vote");
        r.engine->receive(sender, *vote);
        if (r.trace)
            r.trace->record(*r.engine, "receive", static_cast<uint32_t>(vote->kind),
                            vote->view, vote->value.hash, sender, overlayReadyAt, handler);
        pumpPaperShabdiz();
        return;
    }
    ShabdizPacket p;
    try
    {
        std::vector<char> bytes(cm.data.begin(), cm.data.end());
        xdr::xdr_from_opaque(bytes, p);
    }
    catch (std::exception const&)
    {
        CLOG_WARNING(Overlay, "[SHABDIZ REJECT] malformed packet");
        return;
    }
    if (p.wireVersion != WIRE_VERSION)
        return;
    if (p.kind == WORK_BATCH)
    {
        ingressProfile::identify("receive_client_work");
        if (CLIENT_OP_BROADCAST || !(p.origin == sender) || p.hasBlock || !p.dependencies.empty() ||
            !p.selected.empty() || sha256(p.data) != p.blockHash ||
            !r.batch(p.data, p.blockHash))
            return;
        bool added = r.addWork(p.blockHash, p.data);
        if (added && blockProfile::sampled(p.blockHash))
            blockProfile::record("admit", p.blockHash);
        r.engine->workAvailable();
    }
    else
    {
        if (p.kind > static_cast<uint32_t>(PaperShabdiz::Kind::PoolReady))
            return;
        auto m = decode(p);
        m.epoch = cm.dependencyVp;
        if (ingressProfile::history)
        {
            using Kind = PaperShabdiz::Kind;
            if (m.kind == Kind::Prepare || m.kind == Kind::Commit)
                ingressProfile::identify(m.kind == Kind::Prepare ? "prepare_vote" : "commit_vote");
            else if (m.kind == Kind::FastProposal || m.kind == Kind::SlowProposal)
                ingressProfile::identify("receive_proposal");
        }
        bool blockMessage = m.kind == PaperShabdiz::Kind::FastProposal ||
                            m.kind == PaperShabdiz::Kind::SlowProposal ||
                            m.kind == PaperShabdiz::Kind::BlockData;
        if (m.block.has_value() != blockMessage ||
            (!blockMessage && !p.data.empty()) ||
            (m.kind != PaperShabdiz::Kind::Ready && !m.dependencies.empty()) ||
            (m.kind != PaperShabdiz::Kind::SlowProposal &&
             m.kind != PaperShabdiz::Kind::LeaderPool && !m.selected.empty()))
            return;
        if (LOCAL_BLOCK_PROFILE && m.kind == PaperShabdiz::Kind::FastProposal &&
            mApp.getConfig().SEND_CUSTOM_MESSAGE)
        {
            auto seen = Clock::now();
            auto id = sha256(m.block->data);
            if (blockProfile::sampled(id))
                blockProfile::proposalSeen(id, m.view, mApp.getConfig().toStrKey(sender, true),
                                           overlayReadyAt, handler, seen);
        }
        r.engine->receive(sender, m);
    }
    if (r.trace)
        r.trace->record(*r.engine, "receive", p.kind, p.view, p.blockHash, sender,
                        overlayReadyAt, handler);
    if (cm.vp == shabdiz_wire::COMPACT_VERSION)
        peer.supportsShabdizCompactVotes = true;
    pumpPaperShabdiz();
}
} // namespace stellar

