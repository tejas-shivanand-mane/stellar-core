#pragma once

#include <chrono>

namespace stellar::experiment::blockProfile
{
// Local monotonic timestamps for a single incoming message, carried with it
// across main-thread dispatch. Zero means that boundary was not observed.
struct ProposalReceiveTiming
{
    using TimePoint = std::chrono::steady_clock::time_point;
    TimePoint frameReady{};
    TimePoint decoded{};
    TimePoint hmacStart{};
    TimePoint hmacEnd{};
    TimePoint overlayReady{};
};
}
