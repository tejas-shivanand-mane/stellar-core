// Local proposal profiling on a single TCP peer's socket executor.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>

namespace stellar::experiment::blockProfile
{
struct ProposalSend;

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
    };

    // The transport retains the active write's whole prefix until completion.
    // Absolute offsets avoid scanning that prefix or inspecting message bodies.
    uint64_t mCompletedMessages = 0, mCompletedBytes = 0, mEnqueuedBytes = 0;
    std::list<Sample> mSamples;

  public:
    void
    enqueue(size_t messagesAhead, size_t bytes,
            std::shared_ptr<ProposalSend const> const& proposal)
    {
        if (proposal)
            mSamples.push_back({proposal, Clock::now(), mCompletedMessages + messagesAhead,
                                mEnqueuedBytes, messagesAhead, mEnqueuedBytes - mCompletedBytes});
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
                   s.messageIndex - mCompletedMessages, s.byteOffset - mCompletedBytes);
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
