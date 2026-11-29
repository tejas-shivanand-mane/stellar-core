// Copyright 2026 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#pragma once

#include "overlay/ShabdizConsensus.h"
#include "xdr/Stellar-overlay.h"
#include "xdrpp/marshal.h"
#include <memory>

namespace stellar::shabdiz_wire
{
using Consensus = ShabdizConsensus<NodeID, Hash>;
using Kind = Consensus::Kind;
// Full v2 packets advertise this capability in their unused envelope vp.
// A compact packet's data is just the two XDR words (version, vote kind).
constexpr uint32_t COMPACT_VERSION = 3;
constexpr size_t TAG_SIZE = 2 * sizeof(uint32_t);

inline bool
isVote(Kind kind)
{
    return kind == Kind::Prepare || kind == Kind::Commit;
}

inline std::string const&
voteTag(Kind kind)
{
    auto tag = [](Kind k) {
        auto bytes = xdr::xdr_to_opaque(COMPACT_VERSION, static_cast<uint32_t>(k));
        return std::string(bytes.begin(), bytes.end());
    };
    static auto const prepare = tag(Kind::Prepare);
    static auto const commit = tag(Kind::Commit);
    return kind == Kind::Prepare ? prepare : commit;
}

inline std::shared_ptr<StellarMessage>
compactVote(Consensus::Message const& vote)
{
    auto msg = std::make_shared<StellarMessage>();
    msg->type(CUSTOM_MESSAGE);
    auto& cm = msg->customMessage();
    cm.msgType = CUSTOM_SHABDIZ_PAPER;
    cm.vp = COMPACT_VERSION;
    cm.view = vote.view;
    cm.blockHash = vote.value.hash;
    cm.dependencyVp = vote.epoch;
    cm.data = voteTag(vote.kind);
    return msg;
}

inline std::optional<Consensus::Message>
decodeVote(CustomMessage const& cm, NodeID const& sender)
{
    if (cm.vp != COMPACT_VERSION || !cm.view)
        return {};
    Consensus::Message m;
    if (cm.data == voteTag(Kind::Prepare))
        m.kind = Kind::Prepare;
    else if (cm.data == voteTag(Kind::Commit))
        m.kind = Kind::Commit;
    else
        return {};
    m.view = cm.view;
    m.value = {cm.view, cm.blockHash};
    m.epoch = cm.dependencyVp;
    m.origin = sender;
    return m;
}
}
