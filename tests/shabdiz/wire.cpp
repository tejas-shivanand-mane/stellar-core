#include "overlay/ShabdizVoteWire.h"
#include "xdrpp/marshal.h"
#include <cassert>
#include <iostream>
int
main()
{
    using namespace stellar;
    using namespace shabdiz_wire;
    NodeID sender;
    sender.ed25519()[0] = 37;
    for (auto kind : {Kind::Prepare, Kind::Commit})
    {
        Consensus::Message m;
        m.kind = kind;
        m.view = 91;
        m.value = {m.view, Hash{}};
        m.value.hash[0] = 72;
        m.epoch = 55;
        auto wire = xdr::xdr_to_opaque(*compactVote(m));
        StellarMessage received;
        xdr::xdr_from_opaque(wire, received);
        // These same votes use a full v2 packet until the peer advertises
        // compact support. Count StellarMessage bytes before transport framing.
        ShabdizPacket full{};
        full.wireVersion = 2;
        full.kind = static_cast<uint32_t>(kind);
        full.view = full.blockView = m.view;
        full.blockHash = m.value.hash;
        full.origin = sender;
        auto fullBytes = xdr::xdr_to_opaque(full);
        auto legacy = received;
        legacy.customMessage().vp = 0;
        legacy.customMessage().data.assign(fullBytes.begin(), fullBytes.end());
        assert(xdr::xdr_to_opaque(legacy).size() == 308);
        auto cm = received.customMessage();
        assert(wire.size() == 176 && cm.data.size() == TAG_SIZE);
        auto decoded = decodeVote(cm, sender);
        assert(decoded && decoded->kind == kind && decoded->value == m.value &&
               decoded->view == m.view && decoded->epoch == m.epoch &&
               decoded->origin.ed25519() == sender.ed25519() && !decoded->block &&
               decoded->selected.empty() && decoded->dependencies.empty());
        cm.vp = 0; // old peer, no compact capability
        assert(!decodeVote(cm, sender));
        cm.vp = COMPACT_VERSION;
        cm.data.back() = static_cast<char>(Kind::Collect);
        assert(!decodeVote(cm, sender));
        cm.data = voteTag(kind);
        cm.data.front() = 1; // wrong wire version
        assert(!decodeVote(cm, sender));
        cm.data = voteTag(kind);
        cm.data.pop_back();
        assert(!decodeVote(cm, sender));
        cm.data = voteTag(kind);
        cm.view = 0;
        assert(!decodeVote(cm, sender));
    }
    stellar::ShabdizPacket p{};
    p.wireVersion = 2;
    p.kind = 1;
    p.view = 42;
    p.blockView = 42;
    p.selected.resize(256);
    p.dependencies.push_back(p.origin);
    p.hasBlock = true;
    p.data = std::string(90000, 'x');
    p.data[1] = '\0';
    p.blockHash[0] = 3;
    p.parentHash[0] = 7;
    auto bytes = xdr::xdr_to_opaque(p);
    assert(bytes.size() <= 100000);
    stellar::CustomMessage cm{};
    cm.msgType = stellar::CUSTOM_SHABDIZ_PAPER;
    cm.dependencyVp = 19; // committed proposer schedule for this packet
    cm.data.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    auto envelope = xdr::xdr_to_opaque(cm);
    stellar::CustomMessage copy{};
    xdr::xdr_from_opaque(envelope, copy);
    assert(copy.dependencyVp == 19);
    std::vector<char> payload(copy.data.begin(), copy.data.end());
    stellar::ShabdizPacket decoded{};
    xdr::xdr_from_opaque(payload, decoded);
    assert(xdr::xdr_to_opaque(decoded) == bytes);
    auto bad = payload;
    bad.pop_back();
    bool rejected = false;
    try
    {
        xdr::xdr_from_opaque(bad, decoded);
    }
    catch (std::exception const&)
    {
        rejected = true;
    }
    assert(rejected);
    auto domain = xdr::xstring<>("shabdiz-block-v1");
    auto canonical = xdr::xdr_to_opaque(domain, p.view, p.parentHash, p.data);
    p.parentHash[0]++;
    assert(canonical !=
           xdr::xdr_to_opaque(domain, p.view, p.parentHash, p.data));
    std::cout << "Shabdiz packet round-trip and bounds passed: " << bytes.size()
              << " bytes\n";
}
