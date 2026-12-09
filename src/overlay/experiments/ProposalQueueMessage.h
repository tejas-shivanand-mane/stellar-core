// Message labels for the local sender-queue profile.
#pragma once

#include "overlay/ForgetITConsensus.h"
#include "overlay/ShabdizVoteWire.h"
#include "overlay/experiments/ProposalWriteQueue.h"
#include <cstring>
#include <string_view>

namespace stellar::experiment::blockProfile
{
inline std::string_view
queueMessageType(StellarMessage const& message)
{
    if (message.type() != CUSTOM_MESSAGE)
    {
        auto name = xdr::xdr_traits<MessageType>::enum_name(message.type());
        return name ? name : "unknown_overlay";
    }
    auto const& cm = message.customMessage();
    if (cm.msgType != CUSTOM_SHABDIZ_PAPER && cm.msgType != CUSTOM_FORGET_NATIVE)
    {
        auto name = xdr::xdr_traits<CustomMessageType>::enum_name(cm.msgType);
        return name ? name : "unknown_custom";
    }
    if (cm.msgType == CUSTOM_FORGET_NATIVE && !cm.view && cm.data.empty())
        return "forget_progress";

    // Full packets, compact Shabdiz votes and Forget-IT references all start
    // with these two network-order XDR words. Never unpack the batch payload.
    uint32_t header[2];
    if (cm.data.size() >= sizeof(header))
    {
        std::memcpy(header, cm.data.data(), sizeof(header));
        auto version = xdr::swap32le(header[0]);
        auto kind = xdr::swap32le(header[1]);
        if (cm.msgType == CUSTOM_SHABDIZ_PAPER &&
            (version == 2 || version == shabdiz_wire::COMPACT_VERSION))
        {
            using K = shabdiz_wire::Kind;
            switch (static_cast<K>(kind))
            {
            case K::FastProposal: return "shabdiz_fast_proposal";
            case K::SlowProposal: return "shabdiz_slow_proposal";
            case K::Prepare: return "shabdiz_prepare";
            case K::Commit: return "shabdiz_commit";
            case K::Collect: return "shabdiz_collect";
            case K::Send: return "shabdiz_send";
            case K::Echo: return "shabdiz_echo";
            case K::Ready: return "shabdiz_ready";
            case K::Committed: return "shabdiz_committed";
            case K::Wish: return "shabdiz_wish";
            case K::GetBlock: return "shabdiz_get_block";
            case K::BlockData: return "shabdiz_block_data";
            case K::LeaderPool: return "shabdiz_leader_pool";
            case K::PoolReady: return "shabdiz_pool_ready";
            }
        }
        if (cm.msgType == CUSTOM_FORGET_NATIVE && (version == 1 || version == 2))
        {
            using F = ForgetITConsensus<NodeID>;
            switch (kind)
            {
            case F::Prepare: return "forget_prepare";
            case F::Vote1: return "forget_vote1";
            case F::Vote2: return "forget_vote2";
            case F::Echo1: return "forget_echo1";
            case F::Echo2: return "forget_echo2";
            case F::Echo3: return "forget_echo3";
            }
        }
    }
    return cm.msgType == CUSTOM_SHABDIZ_PAPER ? "shabdiz_unknown" : "forget_unknown";
}

template <typename Queue>
QueueTypes
queuePrefixTypes(Queue const& queue, size_t count)
{
    QueueTypes totals;
    for (size_t i = 0; i < count; ++i)
    {
        auto const& frame = queue[i];
        auto& total = totals[queueMessageType(*frame.mMsgPtr)];
        ++total.messages;
        total.bytes += frame.mMessage->raw_size();
    }
    return totals;
}
}
