// Local proposal profiling on a single TCP peer's socket executor.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <string_view>

namespace stellar::experiment::blockProfile
{
struct ProposalSend;

struct QueueTypeTotal
{
    size_t messages = 0;
    uint64_t bytes = 0;
};
using QueueTypes = std::map<std::string_view, QueueTypeTotal>;

class ProposalWriteQueue
{
    using Clock = std::chrono::steady_clock;
    struct Sample
    {
        std::shared_ptr<ProposalSend const> proposal;
        Clock::time_point queued;
        uint64_t messageIndex, byteOffset;
        size_t messagesAhead;
        uint64_t bytesAhead;
        QueueTypes typesAhead;
    };

    // The transport retains the active write's whole prefix until completion.
    // Absolute offsets track totals even as earlier writes complete.
    uint64_t mCompletedMessages = 0, mCompletedBytes = 0, mEnqueuedBytes = 0;
    std::list<Sample> mSamples;

  public:
    template <typename Snapshot>
    void
    enqueue(size_t messagesAhead, size_t bytes,
            std::shared_ptr<ProposalSend const> const& proposal, Snapshot&& snapshot)
    {
        if (proposal)
            mSamples.push_back({proposal, Clock::now(), mCompletedMessages + messagesAhead,
                                mEnqueuedBytes, messagesAhead, mEnqueuedBytes - mCompletedBytes,
                                snapshot(messagesAhead)});
        mEnqueuedBytes += bytes;
    }

    bool
    hasSample(size_t writeCount) const
    {
        return !mSamples.empty() &&
               mSamples.front().messageIndex - mCompletedMessages < writeCount;
    }

    template <typename Reporter>
    void
    submitted(size_t writeCount, Reporter&& report)
    {
        while (hasSample(writeCount))
        {
            auto const& s = mSamples.front();
            report(*s.proposal, s.queued, s.messagesAhead, s.bytesAhead,
                   s.messageIndex - mCompletedMessages, s.byteOffset - mCompletedBytes,
                   s.typesAhead);
            mSamples.pop_front();
        }
    }

    void
    complete(size_t writeCount, size_t bytes)
    {
        mCompletedMessages += writeCount;
        mCompletedBytes += bytes;
    }
};
}
