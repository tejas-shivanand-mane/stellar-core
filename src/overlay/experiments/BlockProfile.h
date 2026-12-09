// Sample the same batch at each stage using its serialized-payload hash.
// Local replicas and shab_client share the Linux monotonic clock.
#pragma once

#include "crypto/Hex.h"
#include "overlay/experiments/ExperimentConfig.h"
#include "util/Logging.h"
#include <chrono>
#include <string>

namespace stellar::experiment::blockProfile
{
using Clock = std::chrono::steady_clock;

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
    CLOG_INFO(Overlay, "[BLOCK PROFILE] stage={} batch={} view={} us={} prev_us={} peer={} parent_pending={}",
              stage, binToHex(batch), view, micros(at), previousUs, peer, parentPending);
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
