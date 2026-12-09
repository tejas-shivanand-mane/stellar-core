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
#include "util/Logging.h"
#include "xdrpp/marshal.h"

namespace stellar
{
using namespace experiment;
namespace
{
using Forget = ForgetITConsensus<NodeID>;
uint64_t
forgetNow()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Version 1 still carries a complete native message. Version 2 may replace
// the value in a healthy vote with one of these link-local references.
enum class VoteEncoding : unsigned
{
    Literal,
    SenderValue,
    RecipientValue,
    SameGuard
};
// Wire-only tags outside the native Bottom/SAFE/Data range.
constexpr unsigned SENDER_VALUE = 3;
constexpr unsigned RECIPIENT_VALUE = 4;
constexpr unsigned SAME_AS_VALUE = 3; // in the guard field

bool
advertisesValue(Forget::Message const& msg)
{
    return msg.view == 1 && msg.value.tag == Forget::Value::Data &&
           msg.guard.tag == Forget::Value::Bottom &&
           (msg.kind == Forget::Prepare || msg.kind == Forget::Vote1);
}

bool
isDataVote(Forget::Message const& msg)
{
    return msg.view == 1 && msg.value.tag == Forget::Value::Data &&
           ((msg.kind == Forget::Vote1 && msg.guard.tag == Forget::Value::Bottom) ||
            (msg.kind == Forget::Vote2 && msg.guard.tag == Forget::Value::Safe));
}

std::shared_ptr<StellarMessage>
forgetEnvelope(uint64_t seq, uint64_t executed)
{
    auto out = std::make_shared<StellarMessage>();
    out->type(CUSTOM_MESSAGE);
    auto& cm = out->customMessage();
    cm.msgType = CUSTOM_FORGET_NATIVE;
    cm.view = seq;
    cm.vp = executed;
    cm.dependencyVp = 1; // advertise reference support, including on v1 packets
    return out;
}

std::shared_ptr<StellarMessage>
forgetPacket(uint64_t seq, uint64_t executed, Forget::Message const& msg,
             VoteEncoding encoding)
{
    ForgetITPacket packet{};
    bool literal = encoding == VoteEncoding::Literal;
    bool sameGuard = encoding == VoteEncoding::SameGuard;
    packet.wireVersion = literal ? 1 : 2;
    packet.kind = msg.kind;
    packet.view = msg.view;
    packet.valueKind = msg.value.tag;
    if (encoding == VoteEncoding::SenderValue)
        packet.valueKind = SENDER_VALUE;
    else if (encoding == VoteEncoding::RecipientValue)
        packet.valueKind = RECIPIENT_VALUE;
    else
        packet.value = msg.value.data;
    packet.guardKind = sameGuard ? SAME_AS_VALUE : msg.guard.tag;
    if (!sameGuard)
        packet.guard = msg.guard.data;
    auto bytes = xdr::xdr_to_opaque(packet);
    auto out = forgetEnvelope(seq, executed);
    out->customMessage().data.assign(bytes.begin(), bytes.end());
    return out;
}

bool
decodeForgetPacket(ForgetITPacket& packet, uint64_t seq, ForgetITWire const& link,
                   Forget const* instance, Forget::Message& msg)
{
    msg = {packet.kind, packet.view,
           {packet.valueKind, std::move(packet.value)},
           {packet.guardKind, std::move(packet.guard)}};
    if (packet.wireVersion == 1)
        return true;
    if (packet.wireVersion != 2)
        return false;
    if (packet.guardKind == SAME_AS_VALUE)
    {
        if (msg.kind != Forget::Vote2 || msg.value.tag != Forget::Value::Data ||
            !msg.guard.data.empty())
            return false;
        msg.guard = msg.value;
        return true;
    }
    if (!msg.value.data.empty() || !msg.guard.data.empty() ||
        (packet.valueKind != SENDER_VALUE && packet.valueKind != RECIPIENT_VALUE))
        return false;
    msg.value.tag = Forget::Value::Data;
    if (!isDataVote(msg))
        return false;
    auto const& entry =
        packet.valueKind == SENDER_VALUE ? link.received : link.sent;
    if (entry.seq == seq && entry.bytes)
    {
        msg.value.data = *entry.bytes;
        return true;
    }
    // A delayed peer may still refer to our view-1 vote after we have
    // advertised the next batch. Use our retained vote for that exact instance.
    if (packet.valueKind != RECIPIENT_VALUE || !instance)
        return false;
    auto const& views = instance->state().views;
    auto first = views.find(1);
    if (first == views.end() || !first->second.vote1)
        return false;
    msg.value.data = first->second.vote1->value.data;
    return true;
}

}

void
OverlayManagerImpl::forwardForgetITClientWork(uint64_t seq)
{
    if (CLIENT_OP_BROADCAST || !mApp.getConfig().SEND_CUSTOM_MESSAGE ||
        normalLeader(seq) == mApp.getConfig().NODE_SEED.getPublicKey())
        return;
    auto it = mNormalWork.find(seq);
    if (it == mNormalWork.end() ||
        it->second.forwarded != std::chrono::steady_clock::time_point{})
        return;
    if (normalSendWork(normalLeader(seq), seq, it->second.data, sha256(it->second.data)))
        it->second.forwarded = std::chrono::steady_clock::now();
}

void
OverlayManagerImpl::stageForgetITClientWork()
{
    if (!g_clientListenerActive)
        return;
    TransactionBatch batch;
    while (clientOpWindow().take(batch))
    {
        auto seq = batch.transactions.front().txnId / SERVER_BATCH_SIZE + 1;
        mNormalWork.try_emplace(seq, NormalWork{batch.serialize()});
        // Work can arrive after the ingress voted for the parent.
        if (seq == mNormalExecuted + 2 && !CLIENT_OP_BROADCAST)
        {
            auto parent = mNormalSlots.find(seq - 1);
            if (parent != mNormalSlots.end() && parent->second.forget)
            {
                auto const& state = parent->second.forget->state();
                auto view = state.views.find(1);
                if (state.view == 1 && view != state.views.end() && view->second.vote1)
                    forwardForgetITClientWork(seq);
            }
        }
    }
}

void
OverlayManagerImpl::sendForgetIT(uint64_t seq, Forget::Message const& msg)
{
    ingressProfile::WorkScope work("send_consensus");
    std::array<std::shared_ptr<StellarMessage>, 4> packets{};
    std::shared_ptr<std::string const> advertised;
    std::optional<Hash> profileBatch;
    auto proposalAt = blockProfile::Clock::time_point{};
    bool vote = isDataVote(msg);
    bool bind = advertisesValue(msg);
    if (LOCAL_BLOCK_PROFILE && msg.view == 1 && msg.value.tag == Forget::Value::Data)
    {
        bool proposal = msg.kind == Forget::Prepare;
        bool quorum = msg.kind == Forget::Vote2 && mApp.getConfig().SEND_CUSTOM_MESSAGE;
        if (proposal || quorum)
        {
            auto id = sha256(msg.value.data);
            if (blockProfile::sampled(id))
            {
                if (proposal)
                {
                    profileBatch = id;
                    proposalAt = blockProfile::Clock::now();
                }
                else
                    blockProfile::record("quorum", id, seq);
            }
        }
    }
    bool sameGuard = msg.guard.tag == Forget::Value::Data && msg.guard == msg.value;
    if (CLIENT_OP_WINDOW && seq % 17 == 0 && msg.view == 1)
    {
        auto wall = std::chrono::system_clock::now().time_since_epoch();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(wall).count();
        if (msg.kind == Forget::Prepare && seq == mNormalExecuted + 1 &&
            mForgetEligibleAt != std::chrono::steady_clock::time_point{})
        {
            auto wait = std::chrono::steady_clock::now() - mForgetEligibleAt;
            CLOG_INFO(Overlay, "[FORGET-IT OP PROPOSAL] view={} block={} unix_us={} eligible_wait_us={}",
                      seq, binToHex(sha256(msg.value.data)), us,
                      std::chrono::duration_cast<std::chrono::microseconds>(wait).count());
            mForgetEligibleAt = {};
        }
        if (msg.kind == Forget::Vote2 && isDataVote(msg) && mApp.getConfig().SEND_CUSTOM_MESSAGE &&
            seq > mForgetTimedVote)
        {
            mForgetTimedVote = seq;
            CLOG_INFO(Overlay, "[FORGET-IT OP VOTE2] view={} block={} unix_us={}",
                      seq, binToHex(sha256(msg.value.data)), us);
        }
    }
    for (auto const& [id, peer] : getAuthenticatedPeers())
    {
        if (!mNormalMembers.count(id))
            continue;
        auto& link = peer->forgetWire;
        auto encoding = VoteEncoding::Literal;
        if (vote && link.supportsReferences)
        {
            if (link.sent.matches(seq, msg.value.data))
                encoding = VoteEncoding::SenderValue;
            else if (link.received.matches(seq, msg.value.data))
                encoding = VoteEncoding::RecipientValue;
        }
        else if (sameGuard && link.supportsReferences)
            encoding = VoteEncoding::SameGuard;
        auto& out = packets[static_cast<unsigned>(encoding)];
        if (!out)
            out = forgetPacket(seq, mNormalExecuted, msg, encoding);
        auto profile = profileBatch
                           ? blockProfile::proposalSend(*profileBatch, seq, id)
                           : nullptr;
        peer->sendMessage(out, true, std::move(profile));
        if (bind && seq > link.sent.seq)
        {
            if (!advertised)
                advertised = std::make_shared<std::string const>(msg.value.data);
            link.sent = {seq, advertised};
        }
    }
    if (profileBatch)
        blockProfile::record("propose", *profileBatch, seq, proposalAt, 0, "-",
                             int(seq > mNormalExecuted + 1));
    if (CLIENT_OP_WINDOW && msg.view == 1 && msg.kind == Forget::Vote1 &&
        seq == mNormalExecuted + 1)
        forwardForgetITClientWork(seq + 1);
    mForgetLastAdvertised = mNormalExecuted;
}

void
OverlayManagerImpl::advertiseForgetITProgress()
{
    auto out = forgetEnvelope(0, mNormalExecuted);
    for (auto const& [id, peer] : getAuthenticatedPeers())
        if (mNormalMembers.count(id))
            peer->sendMessage(out);
    mForgetLastAdvertised = mNormalExecuted;
}

// Batch 1 starts at the fixed client ingress. All replicas anchor the
// same membership order there and advance one position per batch.
void
OverlayManagerImpl::setForgetITIngress(NodeID const& ingress)
{
    auto first = std::find(mNormalLeaders.begin(), mNormalLeaders.end(), ingress);
    std::rotate(mNormalLeaders.begin(), first, mNormalLeaders.end());
    mNormalLeader = ingress;
}

void
OverlayManagerImpl::startForgetIT(uint64_t seq, std::string const& data)
{
    auto& slot = mNormalSlots[seq];
    if (slot.forget)
        return;
    if (!mNormalLeader || data.size() > 90000)
        throw std::invalid_argument(
            "Forget-IT requires a first leader and a batch <=90000 bytes");
    auto leaders = mNormalLeaders;
    auto first = leaders.begin() + (seq - 1) % leaders.size();
    std::rotate(leaders.begin(), first, leaders.end());
    slot.forget = std::make_unique<Forget>(
        mApp.getConfig().NODE_SEED.getPublicKey(), std::move(leaders), data,
        forgetNow(), FORGET_IT_DELTA_MS);
    slot.proposed = true;
    auto early = std::move(slot.forgetEarly);
    slot.forgetEarly.clear();
    for (auto const& m : early)
        slot.forget->receive(m.first, m.second, forgetNow());
}

void
OverlayManagerImpl::handleForgetITMessage(CustomMessage const& cm,
                                          NodeID const& sender,
                                          ForgetITWire& link,
                                          blockProfile::Clock::time_point overlayReadyAt)
{
    auto handler = LOCAL_BLOCK_PROFILE && mApp.getConfig().SEND_CUSTOM_MESSAGE
                       ? blockProfile::Clock::now() : blockProfile::Clock::time_point{};
    ingressProfile::identify("forget_other");
    auto seq = cm.view;
    if (!mNormalMembers.count(sender))
        return;
    link.supportsReferences |= cm.dependencyVp == 1;
    // Instance zero carries only progress when no native packet is pending.
    if (!seq)
    {
        ingressProfile::identify("forget_progress");
        if (cm.data.empty())
            mForgetProgress->report(sender, cm.vp);
        return;
    }
    Forget::Message msg;
    try
    {
        ForgetITPacket packet;
        std::vector<char> bytes(cm.data.begin(), cm.data.end());
        xdr::xdr_from_opaque(bytes, packet);
        auto known = mNormalSlots.find(seq);
        auto instance =
            known == mNormalSlots.end() ? nullptr : known->second.forget.get();
        if (!decodeForgetPacket(packet, seq, link, instance, msg))
            return;
        if (ingressProfile::history)
        {
            if (msg.kind == Forget::Vote1 || msg.kind == Forget::Vote2)
                ingressProfile::identify(msg.kind == Forget::Vote1 ? "prepare_vote" : "commit_vote");
            else if (msg.kind == Forget::Prepare)
                ingressProfile::identify("receive_proposal");
        }
        // Synchronize the link dictionary before the application lookahead
        // filter. Delayed old instances cannot replace its newer binding.
        if (advertisesValue(msg) && msg.guard.data.empty() &&
            seq > link.received.seq)
            link.received = {seq, std::make_shared<std::string const>(msg.value.data)};
        if ((seq > mNormalExecuted && seq - mNormalExecuted > NORMAL_PATH_WINDOW) ||
            (seq <= mNormalExecuted && !mNormalSlots.count(seq)))
            return;
        auto valid = [&](Forget::Value const& value) {
            // The common value was already parsed when this instance started.
            // Full-value equality is retained; avoid reparsing every vote.
            if (value.tag == Forget::Value::Data &&
                instance && value.data == instance->state().input)
                return true;
            return value.valid() &&
                   (value.tag != Forget::Value::Data ||
                    (value.data.size() <= 90000 &&
                     mNormalBatches.get(value.data) &&
                     (!CLIENT_OP_WINDOW || clientOpGroup(value.data, SERVER_BATCH_SIZE) == seq - 1)));
        };
        if (!msg.view || msg.kind < Forget::Prepare ||
            msg.kind > Forget::Echo3 || !valid(msg.value) || !valid(msg.guard))
            return;
    }
    catch (std::exception const&)
    {
        return;
    }
    if (LOCAL_BLOCK_PROFILE && msg.kind == Forget::Prepare && msg.view == 1 &&
        msg.value.tag == Forget::Value::Data && mApp.getConfig().SEND_CUSTOM_MESSAGE)
    {
        auto seen = blockProfile::Clock::now();
        auto id = sha256(msg.value.data);
        if (blockProfile::sampled(id))
            blockProfile::proposalSeen(id, seq, mApp.getConfig().toStrKey(sender, true),
                                       overlayReadyAt, handler, seen);
    }
    mForgetProgress->report(sender, cm.vp);
    if (!mNormalLeader)
    {
        // Same ingress discovery as the existing benchmark, not leader
        // election.
        if (seq == 1 && msg.kind == Forget::Prepare && msg.view == 1 &&
            msg.value.tag == Forget::Value::Data &&
            msg.guard.tag == Forget::Value::Bottom)
            setForgetITIngress(sender);
    }
    auto& slot = mNormalSlots[seq];
    if (!slot.forget)
    {
        // Normally the scheduled leader supplies the input in PREPARE. A
        // full-value vote from the ingress can also arrive first (e.g. a
        // replica saw batch 2's PREPARE before it learned batch 1's schedule).
        // Supplying input casts no vote. The native engine checks all evidence.
        bool proposal = msg.kind == Forget::Prepare &&
                        sender == normalLeader(seq) &&
                        msg.guard.tag == Forget::Value::Bottom;
        bool ingressVote =
            mNormalLeader && sender == *mNormalLeader &&
            !(normalLeader(seq) == mApp.getConfig().NODE_SEED.getPublicKey()) &&
            ((msg.kind == Forget::Vote1 && msg.guard.tag == Forget::Value::Bottom) ||
             (msg.kind == Forget::Vote2 && msg.guard.tag == Forget::Value::Safe));
        if (mNormalLeader && (!mApp.getConfig().SEND_CUSTOM_MESSAGE || CLIENT_OP_BROADCAST) &&
            msg.view == 1 && msg.value.tag == Forget::Value::Data &&
            (proposal || ingressVote))
            startForgetIT(seq, msg.value.data);
        else
        {
            // Votes can overtake the initial proposal across TCP connections.
            if (slot.forgetEarly.empty())
                slot.forgetInputRetryAt = forgetNow() + FORGET_IT_DELTA_MS;
            auto same = [&](auto const& p) {
                return p.first == sender && p.second == msg;
            };
            if (std::find_if(slot.forgetEarly.begin(), slot.forgetEarly.end(),
                             same) == slot.forgetEarly.end())
                slot.forgetEarly.emplace_back(sender, msg);
            return;
        }
    }
    slot.forget->receive(sender, msg, forgetNow());
    normalAdvance(seq);
}

bool
OverlayManagerImpl::advanceForgetIT(uint64_t seq)
{
    auto& slot = mNormalSlots.at(seq);
    if (!slot.forget)
        return false;
    for (auto const& msg : slot.forget->takeOutgoing())
        sendForgetIT(seq, msg);
    if (!slot.decided && slot.forget->state().decision)
    {
        slot.data = *slot.forget->state().decision;
        slot.digest = sha256(slot.data);
        return true;
    }
    return false;
}

void
OverlayManagerImpl::tickForgetIT()
{
    ingressProfile::WorkScope work("protocol_tick");
    // Message handlers drive the healthy path without waiting for this tick.
    // The timer advances views only under Algorithm 1's timeout/echo rules.
    // An individually decided replica can still be needed by a lagging peer.
    // Once everyone has executed a prefix, its timers and late votes can no
    // longer help anyone. Retire it before any timeout can start an echo wave.
    if (mForgetLastAdvertised < mNormalExecuted)
        advertiseForgetITProgress();
    mForgetProgress->report(mApp.getConfig().NODE_SEED.getPublicKey(),
                            mNormalExecuted);
    auto retired = mForgetProgress->retireExecuted(mNormalSlots);
    if (mNormalExecuted)
        CLOG_INFO(Overlay,
                  "[FORGET-IT PROGRESS] executed={} all_executed={} retained={}",
                  mNormalExecuted, retired, mNormalSlots.size());
    auto now = forgetNow();
    std::vector<uint64_t> instances;
    for (auto& [seq, slot] : mNormalSlots)
    {
        if (slot.forget)
            instances.push_back(seq);
        else if (!CLIENT_OP_BROADCAST && seq == mNormalExecuted + 1 && mNormalLeader &&
                 !mApp.getConfig().SEND_CUSTOM_MESSAGE &&
                 !slot.forgetEarly.empty() && now >= slot.forgetInputRetryAt)
        {
            // A silent proposer may never send PREPARE. Buffered native
            // traffic (including the ingress's timeout vote) identifies the
            // instance. Fetch its input and then use ordinary view change.
            slot.forgetInputRetryAt = now + FORGET_IT_DELTA_MS;
            normalSendWork(*mNormalLeader, seq, {}, {});
        }
    }
    for (auto seq : instances)
    {
        auto it = mNormalSlots.find(seq);
        if (it == mNormalSlots.end())
            continue;
        auto oldView = it->second.forget->state().view;
        it->second.forget->tick(now);
        auto view = it->second.forget->state().view;
        if (oldView != view)
            CLOG_INFO(Overlay, "[FORGET-IT VIEW] instance={} view={}", seq,
                      view);
        normalAdvance(seq);
    }
}
}
