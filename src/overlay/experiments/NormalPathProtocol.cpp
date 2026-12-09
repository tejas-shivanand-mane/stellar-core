// Copyright 2014 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#include "crypto/SHA.h"
#include "main/Application.h"
#include "main/Config.h"
#include "overlay/OverlayManagerImpl.h"
#include "overlay/experiments/ExperimentState.h"
#include "overlay/experiments/ClientOpWindow.h"
#include "overlay/experiments/BlockProfile.h"
#include "scp/LocalNode.h"
#include "util/GlobalChecks.h"
#include "util/Logging.h"

namespace stellar
{
using namespace experiment;

void
OverlayManagerImpl::initializeNormalPath()
{
    if (normalPathEnabled())
    {
        auto const& cfg = mApp.getConfig();
        // Forget-IT / IT-HS run independent instances with native view changes.
        // TetraBFT and Simple-IT have native multi-shot leader schedules.
        if (ITHS_MODE && cfg.SEND_CUSTOM_MESSAGE)
            mNormalLeader = cfg.NODE_SEED.getPublicKey();
        mNormalMembers.insert(mApp.getConfig().NODE_SEED.getPublicKey());
        LocalNode::forAllNodes(cfg.QUORUM_SET, [&](NodeID const& id) {
            mNormalMembers.insert(id);
            return true;
        });
        if (FORGET_IT_MODE && (mNormalMembers.size() - 1) % 3 != 0)
            throw std::invalid_argument("Forget-IT Algorithm 1 requires n=3f+1 "
                                        "(e.g. 4, 7, 16, 49 replicas)");
        if (mNormalMembers.size() < 4)
            throw std::invalid_argument(
                "Normal-path protocols need at least four fixed members");
        mNormalLeaders.assign(mNormalMembers.begin(), mNormalMembers.end());
        mNormalQuorum = mNormalMembers.size() - (mNormalMembers.size() - 1) / 3;
        if (FORGET_IT_MODE)
        {
            if (LOCAL_BLOCK_PROFILE)
                blockProfile::startNodeProfile(cfg.SEND_CUSTOM_MESSAGE, cfg.toStrKey(cfg.NODE_SEED.getPublicKey(), true));
            if (CLIENT_OP_WINDOW)
            {
                if (currentWorkload != WORKLOAD_W)
                    throw std::invalid_argument("Forget-IT operation delivery requires WORKLOAD_W");
                CLOG_INFO(Overlay, "[FORGET-IT OP DELIVERY] mode={} port={} ack_node={}",
                          CLIENT_OP_DELIVERY, CLIENT_PORT, cfg.SEND_CUSTOM_MESSAGE);
            }
            if (cfg.SEND_CUSTOM_MESSAGE)
                setForgetITIngress(cfg.NODE_SEED.getPublicKey());
            mForgetProgress.emplace(mNormalLeaders);
        }
        if (ITHS_MODE)
            CLOG_INFO(
                Overlay,
                "[IT-HS-BLOG CONFIG] delta_ms={} clocks=synchronized_wall "
                "lock_evidence=accept initial_lock=view_zero_input",
                ITHS_BLOG_DELTA_MS);
        CLOG_INFO(
            Overlay,
            "[{} CONFIG] members={} quorum={} simple_optimistic={} "
            "native_view_change={} payload={} "
            "simple_commit=round_only rotation=true native_pipeline={}",
            normalPathName(), mNormalMembers.size(), mNormalQuorum,
            SIMPLE_IT_MODE && SIMPLE_IT_OPTIMISTIC, FORGET_IT_MODE || ITHS_MODE,
            FORGET_IT_MODE ? "exact_values_with_peer_references"
                           : ITHS_MODE ? "full_values" : "digest_votes",
            !(FORGET_IT_MODE || ITHS_MODE));
    }
}

bool
OverlayManagerImpl::normalPathEnabled() const
{
    return TETRABFT_MODE || SIMPLE_IT_MODE || FORGET_IT_MODE || ITHS_MODE;
}

char const*
OverlayManagerImpl::normalPathName() const
{
    return ITHS_MODE        ? "IT-HS-BLOG"
           : TETRABFT_MODE  ? "TETRA"
           : SIMPLE_IT_MODE ? "SIMPLE-IT"
                            : "FORGET-IT";
}

CustomMessageType
OverlayManagerImpl::normalProposalType() const
{
    return TETRABFT_MODE    ? CUSTOM_TETRA_PROPOSE
           : SIMPLE_IT_MODE ? CUSTOM_SIMPLE_PROPOSE
                            : CUSTOM_FORGET_PREPARE;
}

uint64_t
OverlayManagerImpl::normalMetadata(uint64_t seq) const
{
    // Simple-IT parent round; Forget-IT fresh instance's view 1; Tetra view 0.
    return SIMPLE_IT_MODE ? seq - 1 : FORGET_IT_MODE ? 1 : 0;
}

void
OverlayManagerImpl::normalSend(CustomMessageType type, uint64_t seq,
                               Hash const& digest, std::string const& data)
{
    auto msg = std::make_shared<StellarMessage>();
    msg->type(CUSTOM_MESSAGE);
    auto& cm = msg->customMessage();
    cm.msgType = type;
    cm.view = seq; // block slot / round (independent instance for Forget-IT)
    cm.vp = type == CUSTOM_SIMPLE_COMMIT ? 0 : normalMetadata(seq);
    // Forget-IT's first-view guard is SAFE, explicitly encoded on vote-2.
    cm.dependencyVp = type == CUSTOM_FORGET_VOTE2 ? 1 : 0;
    cm.blockHash = digest;
    cm.data = data;
    if (TETRABFT_MODE && type == normalProposalType())
        cm.bp = mNormalSlots.at(seq).parent;
    // Direct authenticated channels: identical votes from distinct senders
    // must not be collapsed by the overlay's content-based flood cache.
    for (auto const& peer : getAuthenticatedPeers())
        if (mNormalMembers.count(peer.first))
            peer.second->sendMessage(msg);
}

NodeID const&
OverlayManagerImpl::normalLeader(uint64_t seq) const
{
    releaseAssert(seq > 0 && !mNormalLeaders.empty());
    return mNormalLeaders[(seq - 1) % mNormalLeaders.size()];
}

Hash
OverlayManagerImpl::normalDigest(uint64_t seq, Hash const& parent,
                                 std::string const& data) const
{
    if (FORGET_IT_MODE)
        return sha256(data);
    // Bind the TetraBFT block to its parent hash. Simple-IT instead refers to
    // its parent by round, as in Figure 2; it is not a hash-chain wrapper.
    return sha256((TETRABFT_MODE ? std::string("tetra:") : "simple:") +
                  std::to_string(seq) + ":" +
                  (TETRABFT_MODE ? binToHex(parent) : std::to_string(seq - 1)) +
                  ":" + data);
}

bool
OverlayManagerImpl::normalTakeWork(uint64_t seq, std::string& data)
{
    auto const& cfg = mApp.getConfig();
    auto it = mNormalWork.find(seq);
    if (it == mNormalWork.end() && cfg.SEND_CUSTOM_MESSAGE &&
        g_clientListenerActive)
    {
        TransactionBatch batch;
        std::vector<ClientAck> acks;
        if (tryBuildServerBatch(batch, acks))
        {
            auto payload = batch.serialize();
            g_blockClientAcks[BlockKey{seq, sha256(payload)}] = std::move(acks);
            it = mNormalWork.emplace(seq, NormalWork{std::move(payload)}).first;
        }
        else if (TETRABFT_MODE && mNormalLastReal > mNormalExecuted &&
                 seq > mNormalLastReal && seq - mNormalLastReal <= 3)
        {
            // Empty descendants finalize the last real batch even with only
            // one outstanding client request. They contain no synthetic txns.
            it = mNormalWork.emplace(seq, NormalWork{}).first;
        }
    }
    if (it == mNormalWork.end())
        return false;
    auto const& leader = normalLeader(seq);
    if (leader == cfg.NODE_SEED.getPublicKey())
    {
        data = it->second.data;
        return true;
    }
    if (cfg.SEND_CUSTOM_MESSAGE)
    {
        auto now = std::chrono::steady_clock::now();
        if (it->second.forwarded == std::chrono::steady_clock::time_point{} ||
            now - it->second.forwarded >= std::chrono::seconds(1))
        {
            if (normalSendWork(leader, seq, it->second.data,
                               sha256(it->second.data)))
                it->second.forwarded = now;
        }
    }
    return false;
}

bool
OverlayManagerImpl::normalSendWork(NodeID const& recipient, uint64_t seq,
                                   std::string const& data, Hash const& digest)
{
    ingressProfile::WorkScope work("forward_client_work");
    auto peers = getAuthenticatedPeers();
    auto peer = peers.find(recipient);
    if (peer == peers.end())
        return false;
    auto msg = std::make_shared<StellarMessage>();
    msg->type(CUSTOM_MESSAGE);
    auto& cm = msg->customMessage();
    cm.msgType = CUSTOM_EXPERIMENT_WORK;
    cm.view = seq;
    cm.data = data;
    cm.blockHash = digest;
    if (FORGET_IT_MODE && !data.empty() && blockProfile::sampled(digest))
        blockProfile::record("send", digest, seq, blockProfile::Clock::now(), 0,
                             mApp.getConfig().toStrKey(recipient, true));
    peer->second->sendMessage(msg);
    return true;
}

void
OverlayManagerImpl::normalReceiveWork(CustomMessage const& cm,
                                      NodeID const& sender)
{
    ingressProfile::identify("receive_client_work");
    auto seq = cm.view;
    if (CLIENT_OP_BROADCAST || !seq || !mNormalMembers.count(sender))
        return;
    // An empty Forget-IT work packet requests the input for a stalled
    // instance. Reply only to the requesting replica, even after local commit.
    if (FORGET_IT_MODE && cm.data.empty())
    {
        if (mApp.getConfig().SEND_CUSTOM_MESSAGE && cm.blockHash == Hash{})
        {
            auto slot = mNormalSlots.find(seq);
            if (slot != mNormalSlots.end() && slot->second.forget)
            {
                auto const& input = slot->second.forget->state().input;
                normalSendWork(sender, seq, input, sha256(input));
            }
        }
        return;
    }
    if (seq <= mNormalExecuted ||
        seq - mNormalExecuted > NORMAL_PATH_WINDOW ||
        mNormalWork.count(seq))
        return;
    if (FORGET_IT_MODE)
    {
        auto slot = mNormalSlots.find(seq);
        if (!mNormalLeader || !(sender == *mNormalLeader) ||
            cm.data.size() > 90000 ||
            (slot != mNormalSlots.end() && slot->second.proposed))
            return;
    }
    else if (!(normalLeader(seq) == mApp.getConfig().NODE_SEED.getPublicKey()))
        return;
    if (sha256(cm.data) != cm.blockHash ||
        (!(TETRABFT_MODE && cm.data.empty()) && !mNormalBatches.get(cm.data)))
        return;
    if (CLIENT_OP_WINDOW && clientOpGroup(cm.data, SERVER_BATCH_SIZE) != seq - 1)
        return;
    mNormalWork.emplace(seq, NormalWork{cm.data});
    if (FORGET_IT_MODE && blockProfile::sampled(cm.blockHash))
        blockProfile::record("admit", cm.blockHash, seq);
    normalProp();
}

void
OverlayManagerImpl::normalProp()
{
    uint64_t seq = FORGET_IT_MODE ? mNormalExecuted + 1
                   : ITHS_MODE   ? mNormalNextSeq
                                 : mNormalReady + 1;
    auto existing = mNormalSlots.find(seq);
    if (existing != mNormalSlots.end() && existing->second.proposed)
        return;
    if (FORGET_IT_MODE && CLIENT_OP_WINDOW)
    {
        auto work = mNormalWork.find(seq);
        if (!mNormalLeader || work == mNormalWork.end())
            return;
        // The next instance can use prepositioned input only after this
        // replica has executed its predecessor (seq == mNormalExecuted + 1).
        forwardForgetITClientWork(seq);
        startForgetIT(seq, work->second.data);
        normalAdvance(seq);
        return;
    }
    if (FORGET_IT_MODE && !mApp.getConfig().SEND_CUSTOM_MESSAGE)
    {
        auto work = mNormalWork.find(seq);
        if (work != mNormalWork.end())
        {
            startForgetIT(seq, work->second.data);
            normalAdvance(seq);
        }
        return;
    }
    std::string data;
    if (FORGET_IT_MODE || ITHS_MODE)
    {
        if (!mApp.getConfig().SEND_CUSTOM_MESSAGE || seq != mNormalExecuted + 1)
            return;
        TransactionBatch batch;
        std::vector<ClientAck> acks;
        blockProfile::Clock::time_point filledAt;
        if (!g_clientListenerActive ||
            !tryBuildServerBatch(batch, acks, LOCAL_BLOCK_PROFILE ? &filledAt : nullptr))
            return;
        data = batch.serialize();
        auto digest = sha256(data);
        if (FORGET_IT_MODE && blockProfile::sampled(digest))
            blockProfile::record("ready", digest, seq, filledAt);
        g_blockClientAcks[BlockKey{seq, digest}] = std::move(acks);
        if (ITHS_MODE)
        {
            ++mNormalNextSeq;
            startITHSBlog(seq, data, 0);
        }
        else
        {
            // The scheduled proposer distributes the batch in its native PREPARE.
            if (!(normalLeader(seq) == *mNormalLeader))
                normalSendWork(normalLeader(seq), seq, data, digest);
            startForgetIT(seq, data);
        }
        normalAdvance(seq);
        return;
    }
    else if (!normalTakeWork(seq, data))
        return;
    Hash parent{};
    if (TETRABFT_MODE && seq > 1)
        parent = mNormalSlots.at(seq - 1).digest;
    auto digest = normalDigest(seq, parent, data);
    auto& slot = mNormalSlots[seq];
    slot.digest = digest;
    slot.parent = parent;
    if (!data.empty())
        mNormalLastReal = std::max(mNormalLastReal, seq);
    if (SIMPLE_IT_MODE)
        slot.simple.propose(digest);
    slot.proposed = true;
    slot.data = data;
    normalSend(normalProposalType(), seq, digest, data);
    normalAdvance(seq); // leader casts vote-1 as well
}

void
OverlayManagerImpl::handleNormalMessage(StellarMessage const& msg,
                                        NodeID const& sender)
{
    if (FORGET_IT_MODE || ITHS_MODE)
        return; // Native one-shot packets have a separate decoder and view
                // state.
    auto const& cm = msg.customMessage();
    auto seq = cm.view;
    // Bounded lookahead permits a faster replica to start the next instance
    // before this replica has received the last vote of the previous one.
    // Simple-IT continues the RBC's auxiliary messages briefly after execution.
    bool retainedSimple =
        !FORGET_IT_MODE && seq <= mNormalExecuted && mNormalSlots.count(seq);
    if (!mNormalMembers.count(sender) || seq == 0 ||
        cm.vp != (cm.msgType == CUSTOM_SIMPLE_COMMIT ? 0 : normalMetadata(seq)) ||
        (!retainedSimple && seq <= mNormalExecuted) ||
        (seq > mNormalExecuted && seq - mNormalExecuted > NORMAL_PATH_WINDOW))
        return;
    if (cm.msgType == normalProposalType())
    {
        bool wrongLeader =
            FORGET_IT_MODE ? ((mNormalLeader && !(sender == *mNormalLeader)) ||
                              (!mNormalLeader && seq != 1))
                           : !(sender == normalLeader(seq));
        if (wrongLeader || normalDigest(seq, cm.bp, cm.data) != cm.blockHash ||
            (!TETRABFT_MODE && cm.bp != Hash{}))
            return;
        if (!(TETRABFT_MODE && cm.data.empty()) && !mNormalBatches.get(cm.data))
            return;
        auto& slot = mNormalSlots[seq];
        bool accepted = TETRABFT_MODE
                            ? (!slot.proposed || slot.digest == cm.blockHash)
                            : slot.simple.propose(cm.blockHash);
        if (!accepted)
            return;
        // Bind only after membership, metadata, digest and payload validation.
        if (FORGET_IT_MODE && !mNormalLeader)
            mNormalLeader = sender;
        slot.digest = cm.blockHash;
        slot.proposed = true;
        slot.data = cm.data;
        slot.parent = cm.bp;
        if (!cm.data.empty())
            mNormalLastReal = std::max(mNormalLastReal, seq);
    }
    else
    {
        bool roundCommit = SIMPLE_IT_MODE && cm.msgType == CUSTOM_SIMPLE_COMMIT;
        // Votes refer to the validated proposal by digest; do not retransmit
        // its batch. Simple-IT COMMIT refers only to the round.
        if (roundCommit)
        {
            if (!cm.data.empty() || cm.blockHash != Hash{})
                return;
        }
        else if (!cm.data.empty())
            return;
        if (TETRABFT_MODE)
        {
            if (cm.msgType != CUSTOM_TETRA_VOTE1)
                return; // one vote per block in the native multi-shot path
            mNormalSlots[seq].tetraVotes.record(sender, cm.blockHash);
        }
        else if (SIMPLE_IT_MODE)
        {
            if (!SIMPLE_IT_OPTIMISTIC && (cm.msgType == CUSTOM_SIMPLE_VOTE ||
                                          cm.msgType == CUSTOM_SIMPLE_ACK))
                return;
            if (roundCommit)
                mNormalSlots[seq].simple.commit(sender);
            else
                mNormalSlots[seq].simple.vote(cm.msgType - CUSTOM_SIMPLE_ECHO + 1,
                                              sender, cm.blockHash);
        }
    }
    normalAdvance(seq);
}

void
OverlayManagerImpl::normalAdvance(uint64_t seq)
{
    // Reconsider the affected slot, then only children unblocked by it.
    // Do not rescan the retained history on every vote in the fast path.
    auto current = mNormalSlots.find(seq);
    while (current != mNormalSlots.end() && current->second.proposed)
    {
        auto round = current->first;
        auto oldReady = mNormalReady;
        auto oldNotarized = mNormalNotarized;
        bool decided = ITHS_MODE        ? advanceITHSBlog(round)
                       : TETRABFT_MODE  ? advanceTetraBFT(round)
                       : FORGET_IT_MODE ? advanceForgetIT(round)
                                        : advanceSimpleIT(round);
        if (decided)
        {
            if (FORGET_IT_MODE || ITHS_MODE)
                current->second.decided = true;
            else
            {
                // Simple-IT delivers Log(round); TetraBFT finalizes the prefix
                // ending three ancestors behind a newly notarized block.
                uint64_t last = TETRABFT_MODE ? round - 3 : round;
                for (auto it = mNormalSlots.upper_bound(mNormalExecuted);
                     it != mNormalSlots.end() && it->first <= last; ++it)
                    it->second.decided = true;
            }
        }
        if (FORGET_IT_MODE || ITHS_MODE ||
            (TETRABFT_MODE && oldNotarized == mNormalNotarized) ||
            (SIMPLE_IT_MODE && oldReady == mNormalReady))
            break;
        ++current;
        if (current != mNormalSlots.end() && current->first != round + 1)
            break;
    }

    // Execution is ordered even if network delivery reorders decisions.
    while (true)
    {
        auto it = mNormalSlots.find(mNormalExecuted + 1);
        if (it == mNormalSlots.end() || !it->second.decided)
            break;
        ingressProfile::WorkScope work("execute_block");
        auto const& ready = it->second;
        size_t applied = 0;
        if (!(TETRABFT_MODE && ready.data.empty()))
        {
            auto batch = mNormalBatches.get(ready.data);
            if (!batch)
                throw std::runtime_error("Invalid decided transaction batch");
            applyExperimentBatch(*batch, g_kvStore);
            applied = batch->size();
        }
        ++mNormalExecuted;
        if (LOCAL_BLOCK_PROFILE && FORGET_IT_MODE && mApp.getConfig().SEND_CUSTOM_MESSAGE)
            blockProfile::executed(ready.digest, mNormalExecuted, mForgetProfilePreviousExecutionUs);
        if (FORGET_IT_MODE && CLIENT_OP_WINDOW)
        {
            if ((mNormalExecuted + 1) % 17 == 0 &&
                normalLeader(mNormalExecuted + 1) == mApp.getConfig().NODE_SEED.getPublicKey())
                mForgetEligibleAt = std::chrono::steady_clock::now();
            auto acks = clientOpWindow().finish(mNormalExecuted - 1);
            if (!acks.empty())
                g_blockClientAcks[{mNormalExecuted, ready.digest}] = std::move(acks);
        }
        CLOG_INFO(Overlay, "[{} COMMITTED] seq={} digest={} txns={}",
                  normalPathName(), mNormalExecuted, hexAbbrev(ready.digest),
                  applied);
        if (mApp.getConfig().SEND_CUSTOM_MESSAGE)
            ackClientBatchesForBlock(mNormalExecuted, sha256(ready.data));
        mNormalWork.erase(mNormalExecuted);
    }
    {
        // Bounded benchmark retention lets late messages finish without re-execution.
        while (!mNormalSlots.empty() && mNormalExecuted > NORMAL_PATH_WINDOW &&
               mNormalSlots.begin()->first <
                   mNormalExecuted - NORMAL_PATH_WINDOW)
            mNormalSlots.erase(mNormalSlots.begin());
    }
    normalProp();
}

} // namespace stellar
