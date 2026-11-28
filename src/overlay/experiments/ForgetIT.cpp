// Copyright 2014 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#include "crypto/SHA.h"
#include "main/Application.h"
#include "main/Config.h"
#include "overlay/OverlayManagerImpl.h"
#include "overlay/experiments/ExperimentState.h"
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
}

void
OverlayManagerImpl::sendForgetIT(uint64_t seq, Forget::Message const& msg)
{
    ForgetITPacket packet;
    packet.wireVersion = 1;
    packet.kind = msg.kind;
    packet.view = msg.view;
    packet.valueKind = msg.value.tag;
    packet.value = msg.value.data;
    packet.guardKind = msg.guard.tag;
    packet.guard = msg.guard.data;
    auto bytes = xdr::xdr_to_opaque(packet);
    broadcastForgetIT(seq, bytes);
}

void
OverlayManagerImpl::broadcastForgetIT(uint64_t seq,
                                      std::vector<uint8_t> const& bytes)
{
    auto out = std::make_shared<StellarMessage>();
    out->type(CUSTOM_MESSAGE);
    auto& cm = out->customMessage();
    cm.msgType = CUSTOM_FORGET_NATIVE;
    cm.view = seq; // independent BA instance; packet.view is its protocol view
    cm.vp = mNormalExecuted;
    cm.data.assign(bytes.begin(), bytes.end());
    mForgetLastAdvertised = mNormalExecuted;
    for (auto const& peer : getAuthenticatedPeers())
        if (mNormalMembers.count(peer.first))
            peer.second->sendMessage(out);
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
                                          NodeID const& sender)
{
    auto seq = cm.view;
    if (!mNormalMembers.count(sender))
        return;
    // Instance zero carries only progress when no native packet is pending.
    if (!seq)
    {
        if (cm.data.empty())
            mForgetProgress->report(sender, cm.vp);
        return;
    }
    if ((seq > mNormalExecuted && seq - mNormalExecuted > NORMAL_PATH_WINDOW) ||
        (seq <= mNormalExecuted && !mNormalSlots.count(seq)))
        return;
    Forget::Message msg;
    try
    {
        ForgetITPacket packet;
        std::vector<char> bytes(cm.data.begin(), cm.data.end());
        xdr::xdr_from_opaque(bytes, packet);
        if (packet.wireVersion != 1)
            return;
        msg = {packet.kind,
               packet.view,
               {packet.valueKind, packet.value},
               {packet.guardKind, packet.guard}};
        auto known = mNormalSlots.find(seq);
        auto valid = [&](Forget::Value const& value) {
            // The common value was already parsed when this instance started.
            // Full-value equality is retained; avoid reparsing every vote.
            if (value.tag == Forget::Value::Data &&
                known != mNormalSlots.end() && known->second.forget &&
                value.data == known->second.forget->state().input)
                return true;
            return value.valid() &&
                   (value.tag != Forget::Value::Data ||
                    (value.data.size() <= 90000 &&
                     mNormalBatches.get(value.data)));
        };
        if (!msg.view || msg.kind < Forget::Prepare ||
            msg.kind > Forget::Echo3 || !valid(msg.value) || !valid(msg.guard))
            return;
    }
    catch (std::exception const&)
    {
        return;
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
        if (mNormalLeader && !mApp.getConfig().SEND_CUSTOM_MESSAGE &&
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
    // Message handlers drive the healthy path without waiting for this tick.
    // The timer advances views only under Algorithm 1's timeout/echo rules.
    // An individually decided replica can still be needed by a lagging peer.
    // Once everyone has executed a prefix, its timers and late votes can no
    // longer help anyone. Retire it before any timeout can start an echo wave.
    if (mForgetLastAdvertised < mNormalExecuted)
        broadcastForgetIT(0, {});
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
        else if (seq == mNormalExecuted + 1 && mNormalLeader &&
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
