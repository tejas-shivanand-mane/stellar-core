#include "overlay/experiments/BlockProfile.h"
#include "overlay/experiments/ProposalQueueMessage.h"
#include <cassert>
#include <deque>
#include <vector>

using namespace stellar;
using namespace stellar::experiment::blockProfile;

int
main()
{
    ProposalWriteQueue queue;
    auto a = std::make_shared<ProposalSend>();
    auto b = std::make_shared<ProposalSend>();
    struct Frame
    {
        xdr::msg_ptr mMessage;
        std::shared_ptr<StellarMessage> mMsgPtr;
    };
    std::deque<Frame> frames;
    unsigned snapshots = 0;
    auto enqueue = [&](size_t bytes, std::shared_ptr<StellarMessage> msg,
                       std::shared_ptr<ProposalSend> proposal = {}) {
        frames.push_back({xdr::message_t::alloc(bytes - 4), msg});
        queue.enqueue(frames.size() - 1, bytes, proposal, [&](size_t count) {
            ++snapshots;
            return queuePrefixTypes(frames, count);
        });
    };
    auto complete = [&](size_t count, size_t bytes) {
        frames.erase(frames.begin(), frames.begin() + count);
        queue.complete(count, bytes);
    };
    auto packet = [](CustomMessageType type, auto const& native) {
        auto msg = std::make_shared<StellarMessage>();
        msg->type(CUSTOM_MESSAGE);
        auto& cm = msg->customMessage();
        cm.msgType = type;
        cm.view = 1;
        auto data = xdr::xdr_to_opaque(native);
        cm.data.assign(data.begin(), data.end());
        return msg;
    };
    using Kind = shabdiz_wire::Kind;
    shabdiz_wire::Consensus::Message vote;
    vote.kind = Kind::Commit;
    vote.view = 1;
    auto commit = shabdiz_wire::compactVote(vote);
    ShabdizPacket full{};
    full.wireVersion = 2;
    full.kind = static_cast<uint32_t>(Kind::Committed);
    auto committed = packet(CUSTOM_SHABDIZ_PAPER, full);
    ForgetITPacket forget{};
    forget.kind = ForgetITConsensus<NodeID>::Vote1;
    forget.wireVersion = 2;
    auto vote1 = packet(CUSTOM_FORGET_NATIVE, forget);
    forget.wireVersion = 1;
    forget.kind = ForgetITConsensus<NodeID>::Vote2;
    assert(queueMessageType(*packet(CUSTOM_FORGET_NATIVE, forget)) == "forget_vote2");
    auto progress = std::make_shared<StellarMessage>();
    progress->type(CUSTOM_MESSAGE);
    progress->customMessage().msgType = CUSTOM_FORGET_NATIVE;
    assert(queueMessageType(*progress) == "forget_progress");
    progress->customMessage().view = 1;
    assert(queueMessageType(*progress) == "forget_unknown");
    auto hello = std::make_shared<StellarMessage>();
    hello->type(HELLO);
    assert(queueMessageType(*hello) == "HELLO");
    struct Observation
    {
        ProposalSend const* proposal;
        size_t ahead;
        uint64_t bytes, writeAhead, writeBytes;
        QueueTypes queueTypes, writeTypes;
    };
    std::vector<Observation> log;
    auto record = [&](ProposalSend const& p, Clock::time_point queued, size_t ahead,
                      uint64_t bytes, uint64_t writeAhead, uint64_t writeBytes,
                      QueueTypes const& types) {
        assert(queued <= Clock::now());
        log.push_back({&p, ahead, bytes, writeAhead, writeBytes, types,
                       queuePrefixTypes(frames, writeAhead)});
    };

    enqueue(120, committed);
    assert(!queue.hasSample(1)); // This write is now in flight.
    enqueue(50, commit);
    assert(snapshots == 0);
    enqueue(80, vote1, a);
    enqueue(90, vote1, b);
    enqueue(60, hello, a); // Same proposal metadata on a later queue entry.
    complete(1, 120);

    assert(!queue.hasSample(1)); // First remaining message is unsampled.
    queue.submitted(3, record);  // One write containing two sampled proposals.
    assert(log.size() == 2);
    assert(log[0].proposal == a.get() && log[0].ahead == 2 && log[0].bytes == 170);
    assert(log[0].writeAhead == 1 && log[0].writeBytes == 50);
    assert(log[1].proposal == b.get() && log[1].ahead == 3 && log[1].bytes == 250);
    assert(log[1].writeAhead == 2 && log[1].writeBytes == 130);
    assert(log[0].queueTypes.size() == 2 && log[0].writeTypes.size() == 1);
    assert(log[0].queueTypes.at("shabdiz_committed").bytes == 120);
    assert(log[0].writeTypes.at("shabdiz_commit").bytes == 50);
    assert(log[1].writeTypes.at("forget_vote1").bytes == 80);
    complete(3, 220);

    queue.submitted(1, record); // Later write starts with the pending proposal.
    assert(log.size() == 3 && log[2].ahead == 4 && log[2].bytes == 340);
    assert(log[2].writeAhead == 0 && log[2].writeBytes == 0);
    assert(log[2].queueTypes.at("forget_vote1").messages == 2);
    assert(log[2].queueTypes.at("forget_vote1").bytes == 170);
    assert(log[2].writeTypes.empty());
    complete(1, 60);

    enqueue(31, hello, b); // Immediate submission on an idle link.
    queue.submitted(1, record);
    assert(log.size() == 4 && log[3].ahead == 0 && log[3].bytes == 0);
    assert(log[3].writeAhead == 0 && log[3].writeBytes == 0);
    assert(log[3].queueTypes.empty() && snapshots == 4);
    assert(!queue.hasSample(1));
}
