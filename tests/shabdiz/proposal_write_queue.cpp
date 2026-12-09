#include "overlay/experiments/BlockProfile.h"
#include "overlay/experiments/ProposalWriteQueue.h"
#include <cassert>
#include <vector>

using namespace stellar::experiment::blockProfile;

int
main()
{
    ProposalWriteQueue queue;
    auto a = std::make_shared<ProposalSend>();
    auto b = std::make_shared<ProposalSend>();
    struct Observation
    {
        ProposalSend const* proposal;
        size_t ahead;
        uint64_t bytes, writeAhead, writeBytes;
    };
    std::vector<Observation> log;
    auto record = [&](ProposalSend const& p, Clock::time_point queued, size_t ahead,
                      uint64_t bytes, uint64_t writeAhead, uint64_t writeBytes) {
        assert(queued <= Clock::now());
        log.push_back({&p, ahead, bytes, writeAhead, writeBytes});
    };

    queue.enqueue(0, 120, {});
    assert(!queue.hasSample(1)); // This write is now in flight.
    queue.enqueue(1, 50, {});
    queue.enqueue(2, 80, a);
    queue.enqueue(3, 90, b);
    queue.enqueue(4, 60, a); // Same proposal metadata on a later queue entry.
    queue.complete(1, 120);

    assert(!queue.hasSample(1)); // First remaining message is unsampled.
    queue.submitted(3, record);  // One write containing two sampled proposals.
    assert(log.size() == 2);
    assert(log[0].proposal == a.get() && log[0].ahead == 2 && log[0].bytes == 170);
    assert(log[0].writeAhead == 1 && log[0].writeBytes == 50);
    assert(log[1].proposal == b.get() && log[1].ahead == 3 && log[1].bytes == 250);
    assert(log[1].writeAhead == 2 && log[1].writeBytes == 130);
    queue.complete(3, 220);

    queue.submitted(1, record); // Later write starts with the pending proposal.
    assert(log.size() == 3 && log[2].ahead == 4 && log[2].bytes == 340);
    assert(log[2].writeAhead == 0 && log[2].writeBytes == 0);
    queue.complete(1, 60);

    queue.enqueue(0, 31, b); // Immediate submission on an idle link.
    queue.submitted(1, record);
    assert(log.size() == 4 && log[3].ahead == 0 && log[3].bytes == 0);
    assert(log[3].writeAhead == 0 && log[3].writeBytes == 0);
    assert(!queue.hasSample(1));
}
