// Sample the same batch at each stage using its serialized-payload hash.
// Local replicas and shab_client share the Linux monotonic clock.
#pragma once

#include "crypto/Hex.h"
#include "crypto/SecretKey.h"
#include "overlay/experiments/ExperimentConfig.h"
#include "overlay/experiments/IngressCallbackProfile.h"
#include "overlay/experiments/ProposalReceiveTiming.h"
#include "util/Logging.h"
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <sstream>
#include <string>

namespace stellar::experiment::blockProfile
{
using Clock = std::chrono::steady_clock;

inline void
startNodeProfile(bool ingress, std::string const& node)
{
    bool callbacks = ingress && PROFILE_INGRESS_CALLBACKS;
    if (callbacks)
        ingressProfile::enable();
    CLOG_INFO(Overlay, "[BLOCK PROFILE NODE] version=7 callbacks={} id={}", callbacks, node);
}

inline bool
sampled(Hash const& batch)
{
    return LOCAL_BLOCK_PROFILE && (batch[0] & 15) == 0;
}

inline int64_t
micros(Clock::time_point t)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               t.time_since_epoch()).count();
}

inline void
record(char const* stage, Hash const& batch, uint64_t view = 0,
       Clock::time_point at = Clock::now(), int64_t previousUs = 0,
       std::string const& peer = "-", int parentPending = -1)
{
    ingressProfile::WorkScope work("profile_output");
    CLOG_INFO(Overlay, "[BLOCK PROFILE] stage={} batch={} view={} us={} prev_us={} peer={} parent_pending={}",
              stage, binToHex(batch), view, micros(at), previousUs, peer, parentPending);
}

// Local-only metadata follows a sampled outbound TCP send across the overlay
// thread. The local notebook records only the copy sent to the ingress.
struct ProposalSend
{
    Hash batch;
    uint64_t view;
    NodeID recipient;
    Clock::time_point handoff;
};

inline std::shared_ptr<ProposalSend const>
proposalSend(Hash const& batch, uint64_t view, NodeID const& recipient)
{
    static auto const ingress = []() -> std::optional<NodeID> {
        auto key = std::getenv("STELLAR_EXPERIMENT_PROFILE_INGRESS");
        return key ? std::optional<NodeID>(KeyUtils::fromStrKey<NodeID>(key)) : std::nullopt;
    }();
    if (ingress && !(*ingress == recipient))
        return {};
    auto send = std::make_shared<ProposalSend>();
    send->batch = batch;
    send->view = view;
    send->recipient = recipient;
    send->handoff = Clock::now();
    return send;
}

inline void
proposalSeen(Hash const& batch, uint64_t view, std::string const& sender,
             ProposalReceiveTiming const& timing, Clock::time_point handler, Clock::time_point seen)
{
    ingressProfile::WorkScope work("profile_output");
    std::vector<ingressProfile::Span> spans;
    std::ostringstream timeline;
    if (ingressProfile::history &&
        ingressProfile::history->describe(micros(timing.overlayReady), micros(handler), spans))
    {
        for (auto const& span : spans)
            timeline << span.relation << ',' << span.id << ',' << span.callback << ','
                     << span.work << ',' << span.us << '|';
    }
    else
        timeline << (ingressProfile::history ? "unavailable" : "off");
    CLOG_INFO(Overlay, "[BLOCK PROFILE] stage=proposal_seen batch={} view={} us={} prev_us=0 peer={} "
                       "parent_pending=-1 overlay_us={} handler_us={} callbacks={} "
                       "frame_ready_us={} decoded_us={} hmac_start_us={} hmac_end_us={}",
              binToHex(batch), view, micros(seen), sender, micros(timing.overlayReady),
              micros(handler), timeline.str(), micros(timing.frameReady), micros(timing.decoded),
              micros(timing.hmacStart), micros(timing.hmacEnd));
}

inline void
batchReady(Hash const& batch, uint64_t view, Clock::time_point filled,
           Clock::time_point staged, bool onDemand)
{
    ingressProfile::WorkScope work("profile_output");
    CLOG_INFO(Overlay, "[BLOCK PROFILE] stage=ready batch={} view={} us={} prev_us=0 peer=- parent_pending=-1 staged_us={} on_demand={}",
              binToHex(batch), view, micros(filled), micros(staged), int(onDemand));
}

inline void
proposed(Hash const& batch, uint64_t view, Clock::time_point proposal,
         bool parentPending, Clock::time_point eligible)
{
    ingressProfile::WorkScope work("profile_output");
    CLOG_INFO(Overlay, "[BLOCK PROFILE] stage=propose batch={} view={} us={} prev_us=0 peer=- parent_pending={} eligible_us={}",
              binToHex(batch), view, micros(proposal), int(parentPending), micros(eligible));
}

// Update the preceding execution time for every block, including unsampled ones.
inline void
executed(Hash const& batch, uint64_t view, int64_t& previousUs)
{
    auto now = Clock::now();
    if (sampled(batch) && previousUs)
        record("execute", batch, view, now, previousUs);
    previousUs = micros(now);
}
}
