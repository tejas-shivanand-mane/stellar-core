#pragma once

// Copyright 2014 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#include "Peer.h"
#include "PeerAuth.h"
#include "PeerDoor.h"
#include "PeerManager.h"
#include "herder/TxSetFrame.h"
#include "ledger/LedgerTxn.h"
#include "overlay/Floodgate.h"
#include "overlay/ForgetITConsensus.h"
#include "overlay/ITHSBlogConsensus.h"
#include "overlay/NormalPathConsensus.h"
#include "overlay/ExperimentBatch.h"
#include "overlay/OverlayManager.h"
#include "overlay/OverlayMetrics.h"
#include "overlay/SurveyManager.h"
#include "overlay/TxDemandsManager.h"
#include "overlay/experiments/ExperimentConfig.h"
#include "util/Timer.h"

#include "medida/metrics_registry.h"
#include "util/RandomEvictionCache.h"

#include <future>
#include <set>
#include <vector>

namespace medida
{
class Meter;
class Counter;
}

/*
Maintain the set of peers we are connected to
*/
namespace stellar
{
struct ShabdizRuntime;

    void submitNextBatchOfTransactions(Application& app);

class OverlayManagerImpl : public OverlayManager
{
  protected:
    Application& mApp;
    std::set<PeerBareAddress> mConfigurationPreferredPeers;

    struct PeersList
    {
        explicit PeersList(OverlayManagerImpl& overlayManager,
                           medida::MetricsRegistry& metricsRegistry,
                           std::string const& directionString,
                           std::string const& cancelledName,
                           int maxAuthenticatedCount,
                           std::shared_ptr<SurveyManager> sm);

        medida::Meter& mConnectionsAttempted;
        medida::Meter& mConnectionsEstablished;
        medida::Meter& mConnectionsDropped;
        medida::Meter& mConnectionsCancelled;

        OverlayManagerImpl& mOverlayManager;
        std::string mDirectionString;
        size_t mMaxAuthenticatedCount;
        std::shared_ptr<SurveyManager> mSurveyManager;

        std::vector<Peer::pointer> mPending;
        std::map<NodeID, Peer::pointer> mAuthenticated;
        // Keep dropped peers alive, just so overlay thread can still
        // safely perform delayed shutdown, etc; when overlay thread is done and
        // main is the only user left, release all references
        std::unordered_set<Peer::pointer> mDropped;

        Peer::pointer byAddress(PeerBareAddress const& address) const;
        void removePeer(Peer* peer);
        bool moveToAuthenticated(Peer::pointer peer);
        bool acceptAuthenticatedPeer(Peer::pointer peer);
        void shutdown();
    };

    std::shared_ptr<int> mLiveInboundPeersCounter;

    PeersList& getPeersList(Peer* peer);

    PeerManager mPeerManager;
    PeerDoor mDoor;
    PeerAuth mAuth;
    std::atomic<bool> mShuttingDown;

    OverlayMetrics mOverlayMetrics;

    // NOTE: bool is used here as a placeholder, since no ValueType is needed.
    RandomEvictionCache<uint64_t, bool> mMessageCache;

    void tick();
    void tickExperiment();
    void tickSCPBenchmark();
    void prop();
    void legacyProp(bool ithsMode);
    void shabdizProp();
    void shabdizCollect();
    void acceptShabdizLocalProposal(CustomMessage const& cm);
    void deliverBufferedForCurrentView();
    void handleShabdizMessage(StellarMessage const& msg, Peer::pointer peer);
    bool paperShabdizEnabled() const;
    void initializePaperShabdiz();
    void tickPaperShabdiz();
    void pumpPaperShabdiz();
    void receivePaperShabdiz(CustomMessage const& msg, Peer& peer,
                            std::chrono::steady_clock::time_point overlayReadyAt);
    std::shared_ptr<ShabdizRuntime> mPaperShabdiz;
    std::unique_ptr<VirtualTimer> mPaperShabdizTimer;
    void initializeNormalPath();
    ExperimentBatchCache mNormalBatches{BatchRules::NormalPath,
                                        experiment::SERVER_BATCH_SIZE};
    bool advanceITHSBlog(uint64_t seq);
    void tickITHSBlog();
    void armITHSBlogTimer();
    void startITHSBlog(uint64_t seq, std::string const& data, uint64_t epoch);
    void handleITHSBlogMessage(CustomMessage const& cm, NodeID const& sender);
    void sendITHSBlog(uint64_t seq, ITHSBlogPacket const& packet,
                      std::optional<NodeID> const& recipient = {});
    std::unique_ptr<VirtualTimer> mITHSBlogTimer;
    std::optional<uint64_t> mITHSBlogDeadline;
    std::set<uint64_t> mITHSBlogActive;
    bool advanceTetraBFT(uint64_t seq);
    bool advanceForgetIT(uint64_t seq);
    void tickForgetIT();
    void stageForgetITClientWork();
    void forwardForgetITClientWork(uint64_t seq);
    int64_t mForgetProfilePreviousExecutionUs = 0;
    std::chrono::steady_clock::time_point mForgetEligibleAt{};
    uint64_t mForgetTimedVote = 0;
    void handleForgetITMessage(CustomMessage const& cm, NodeID const& sender,
                               ForgetITWire& link,
                               std::chrono::steady_clock::time_point overlayReadyAt);
    void setForgetITIngress(NodeID const& ingress);
    void startForgetIT(uint64_t seq, std::string const& data);
    void sendForgetIT(uint64_t seq,
                      ForgetITConsensus<NodeID>::Message const& msg);
    void advertiseForgetITProgress();
    std::optional<ForgetITProgress<NodeID>> mForgetProgress;
    uint64_t mForgetLastAdvertised = 0;
    bool advanceSimpleIT(uint64_t seq);
    void pbftProp();
    // TetraBFT/Simple-IT proposals supply the batch; their votes use digests.
    // Native Forget-IT carries complete values, including lock and guard.
    // Never execute an instance before its proposal data is available.
    struct NormalSlot
    {
        // Multi-shot TetraBFT: one vote per block, four notarized blocks.
        DigestVotes<NodeID, Hash> tetraVotes;
        Hash parent{};
        bool tetraVoted = false;
        bool tetraNotarized = false;
        std::unique_ptr<ForgetITConsensus<NodeID>> forget;
        uint64_t forgetInputRetryAt = 0;
        std::vector<std::pair<NodeID, ForgetITConsensus<NodeID>::Message>>
            forgetEarly;
        std::unique_ptr<ITHSBlogConsensus<NodeID>> iths;
        std::string ithsInput;
        std::vector<std::pair<NodeID, ITHSBlogPacket>> ithsEarly;
        SimpleITNormal<NodeID, Hash> simple;
        Hash digest;
        std::string data;
        bool proposed = false;
        bool decided = false;
    };
    std::set<NodeID> mNormalMembers;
    std::optional<NodeID> mNormalLeader;
    std::map<uint64_t, NormalSlot> mNormalSlots;
    uint64_t mNormalNextSeq = 1; // next IT-HS instance at the ingress
    uint64_t mNormalReady = 0;   // next proposal may overlap current commit
    uint64_t mNormalNotarized = 0;
    uint64_t mNormalLastReal = 0;
    std::vector<NodeID> mNormalLeaders;
    struct NormalWork
    {
        std::string data;
        std::chrono::steady_clock::time_point forwarded{};
    };
    std::map<uint64_t, NormalWork> mNormalWork;
    NodeID const& normalLeader(uint64_t seq) const;
    Hash normalDigest(uint64_t seq, Hash const& parent,
                      std::string const& data) const;
    bool normalTakeWork(uint64_t seq, std::string& data);
    bool normalSendWork(NodeID const& recipient, uint64_t seq,
                        std::string const& data, Hash const& digest);
    void normalReceiveWork(CustomMessage const& cm, NodeID const& sender);
    uint64_t mNormalExecuted = 0;
    size_t mNormalQuorum = 0;
    bool normalPathEnabled() const;
    char const* normalPathName() const;
    CustomMessageType normalProposalType() const;
    uint64_t normalMetadata(uint64_t seq) const;
    void normalProp();
    void normalAdvance(uint64_t seq);
    void normalSend(CustomMessageType type, uint64_t seq, Hash const& digest,
                   std::string const& data = {});
    void handleNormalMessage(StellarMessage const& msg, NodeID const& sender);
    struct PbftRuntime;
    std::shared_ptr<PbftRuntime> mPbft;
    std::unique_ptr<VirtualTimer> mPbftTimer;
    void armPbftTimer();
    void initializePBFT();
    void tickPBFT();
    void handlePBFTMessage(CustomMessage const& msg, NodeID const& sender);

    void tryCommitShabdizBlock(uint64_t view, Hash const& blockHash);

    void updateTimerAndMaybeDropRandomPeer(bool shouldDrop);
    VirtualTimer mTimer;
    VirtualTimer mPeerIPTimer;
    std::optional<VirtualClock::time_point> mLastOutOfSyncReconnect;

    friend class OverlayManagerTests;
    friend class Simulation;

    Floodgate mFloodGate;
    TxDemandsManager mTxDemandsManager;

    std::shared_ptr<SurveyManager> mSurveyManager;

    PeersList mInboundPeers;
    PeersList mOutboundPeers;
    int availableOutboundPendingSlots() const;

  public:
    OverlayManagerImpl(Application& app);
    ~OverlayManagerImpl();

    void clearLedgersBelow(uint32_t ledgerSeq, uint32_t lclSeq) override;
    bool recvFloodedMsgID(Peer::pointer peer, Hash const& msgID) override;
    void sendPrepare( uint64_t view, Hash const& blockHash, std::string const& data) override;
    void sendCommit( uint64_t view, Hash const& blockHash, std::string const& data) override;
    void sendExecute( uint64_t view, Hash const& blockHash, std::string const& data) override;


    void startClientListener(int port = experiment::CLIENT_PORT);

    void recvCustomMessage(StellarMessage const& stellarMsg,
                           std::shared_ptr<Peer> peer,
                           std::chrono::steady_clock::time_point overlayReadyAt = {}) override;

    void recvTransaction(TransactionFrameBasePtr transaction,
                         Peer::pointer peer, Hash const& index) override;
    void forgetFloodedMsg(Hash const& msgID) override;
    void recvTxDemand(FloodDemand const& dmd, Peer::pointer peer) override;
    bool
    broadcastMessage(std::shared_ptr<StellarMessage const> msg,
                     std::optional<Hash> const hash = std::nullopt) override;
    void connectTo(PeerBareAddress const& address) override;

    void maybeAddInboundConnection(Peer::pointer peer) override;
    bool addOutboundConnection(Peer::pointer peer) override;
    void removePeer(Peer* peer) override;
    void storeConfigPeers();
    void purgeDeadPeers();

    bool acceptAuthenticatedPeer(Peer::pointer peer) override;
    bool isPreferred(Peer* peer) const override;
    std::vector<Peer::pointer> const& getInboundPendingPeers() const override;
    std::vector<Peer::pointer> const& getOutboundPendingPeers() const override;
    std::vector<Peer::pointer> getPendingPeers() const override;

    virtual std::shared_ptr<int> getLiveInboundPeersCounter() const override;

    int getPendingPeersCount() const override;
    std::map<NodeID, Peer::pointer> const&
    getInboundAuthenticatedPeers() const override;
    std::map<NodeID, Peer::pointer> const&
    getOutboundAuthenticatedPeers() const override;
    std::map<NodeID, Peer::pointer> getAuthenticatedPeers() const override;
    int getAuthenticatedPeersCount() const override;

    // returns nullptr if the passed peer isn't found
    Peer::pointer getConnectedPeer(PeerBareAddress const& address) override;

    std::vector<Peer::pointer> getRandomAuthenticatedPeers() override;
    std::vector<Peer::pointer> getRandomInboundAuthenticatedPeers() override;
    std::vector<Peer::pointer> getRandomOutboundAuthenticatedPeers() override;

    std::set<Peer::pointer> getPeersKnows(Hash const& h) override;

    OverlayMetrics& getOverlayMetrics() override;
    PeerAuth& getPeerAuth() override;

    PeerManager& getPeerManager() override;

    SurveyManager& getSurveyManager() override;

    void start() override;
    void shutdown() override;

    bool isShuttingDown() const override;

    void recordMessageMetric(StellarMessage const& stellarMsg,
                             Peer::pointer peer) override;

    SearchableSnapshotConstPtr& getOverlayThreadSnapshot() override;

  private:
    struct ResolvedPeers
    {
        std::vector<PeerBareAddress> known;
        std::vector<PeerBareAddress> preferred;
        bool errors;
    };

    std::map<PeerType, std::unique_ptr<RandomPeerSource>> mPeerSources;
    std::future<ResolvedPeers> mResolvedPeers;
    bool mResolvingPeersWithBackoff;
    int mResolvingPeersRetryCount;
    RandomEvictionCache<Hash, std::weak_ptr<CapacityTrackedMessage>>
        mScheduledMessages;

    // Snapshot of ledger state for use ONLY by the overlay thread
    SearchableSnapshotConstPtr mOverlayThreadSnapshot;

    void triggerPeerResolution();
    std::pair<std::vector<PeerBareAddress>, bool>
    resolvePeers(std::vector<std::string> const& peers);
    void storePeerList(std::vector<PeerBareAddress> const& addresses,
                       bool setPreferred, bool startup);

    virtual bool connectToImpl(PeerBareAddress const& address,
                               bool forceoutbound);
    int connectTo(int maxNum, PeerType peerType);
    int connectTo(std::vector<PeerBareAddress> const& peers,
                  bool forceoutbound);
    std::vector<PeerBareAddress> getPeersToConnectTo(int maxNum,
                                                     PeerType peerType);

    bool moveToAuthenticated(Peer::pointer peer);

    int availableOutboundAuthenticatedSlots() const;
    int nonPreferredAuthenticatedCount() const;

    virtual bool isPossiblyPreferred(std::string const& ip) const override;
    virtual bool haveSpaceForConnection(std::string const& ip) const override;

    void updateSizeCounters();

    void extractPeersFromMap(std::map<NodeID, Peer::pointer> const& peerMap,
                             std::vector<Peer::pointer>& result);
    void shufflePeerList(std::vector<Peer::pointer>& peerList);
    uint32_t getFlowControlBytesTotal() const override;

    // Returns `true` iff the overlay can accept the outbound peer at `address`.
    // Logs whenever a peer cannot be accepted.
    bool canAcceptOutboundPeer(PeerBareAddress const& address) const;

    bool checkScheduledAndCache(
        std::shared_ptr<CapacityTrackedMessage> tracker) override;
};
}
