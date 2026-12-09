#!/usr/bin/env python3
"""Exercise the production normal-path adapters with queued network delivery.

Run after configuring/building XDR headers: python tests/tetrabft/multishot.py
Add --sanitize for ASan/UBSan. Only transport, client queue, and app are stubbed;
consensus transitions and direct client admission are compiled from production sources.
"""
import argparse
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def strip(path):
    return '\n'.join(line for line in (ROOT / path).read_text().splitlines()
                     if not line.startswith(('#include', '#pragma')))


PRE = r'''
#include "xdr/Stellar-overlay.h"
#include "util/XDROperators.h"
#include "overlay/experiments/ClientOpWindow.h"
#include "overlay/NormalPathConsensus.h"
#include "overlay/ExperimentBatch.h"
#include "overlay/ForgetITConsensus.h"
#include "overlay/ForgetITWire.h"
#include "overlay/ITHSBlogConsensus.h"
#include <functional>
#include "xdrpp/marshal.h"
#include <openssl/sha.h>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <iostream>
#include <random>
#define CLOG_INFO(...) ((void)0)
#define releaseAssert(x) assert(x)
namespace stellar {
Hash sha256(std::string const& s) { Hash h{}; SHA256((unsigned char const*)s.data(),s.size(),h.data());return h; }
std::string binToHex(Hash const& h){static char const* hex="0123456789abcdef";std::string s;for(auto b:h){s+=hex[b>>4];s+=hex[b&15];}return s;}
NodeID node(int n){NodeID id;id.ed25519()[31]=n;return id;}
struct Delivery {int sender, receiver;StellarMessage message;};
std::vector<Delivery> events;
int active=-1;
uint64_t fakeForgetNow=0;
bool advertiseVoteReferences=true;
struct VoteTraffic {size_t literal=0, compact=0, bytes=0;};
std::map<std::pair<uint64_t,unsigned>,VoteTraffic> voteTraffic;
uint64_t fakeITHSNow=1000;
std::set<std::pair<uint64_t,int>> proposals;
std::map<uint64_t,int> acked;

void emit(int receiver,StellarMessage const& m){
 auto const& cm=m.customMessage();
 auto t=cm.msgType;
 assert(t!=CUSTOM_EXPERIMENT_WORK);
 if(t==CUSTOM_ITHS_BLOG){ITHSBlogPacket p;std::vector<char> b(m.customMessage().data.begin(),m.customMessage().data.end());xdr::xdr_from_opaque(b,p);if(p.kind==0)assert(p.value.empty());if(p.kind==2)proposals.emplace(m.customMessage().view,active);if(p.kind==6)assert(p.view==0);}
 if(t==CUSTOM_FORGET_NATIVE && cm.view){
  ForgetITPacket p;std::vector<char> bytes(cm.data.begin(),cm.data.end());xdr::xdr_from_opaque(bytes,p);
  if(p.kind==1)proposals.emplace(cm.view,active);
  if(p.view==1 && (p.kind==2 || p.kind==3)){
   auto& traffic=voteTraffic[{cm.view,p.kind}];
   traffic.bytes+=xdr::xdr_size(m);
   if(p.wireVersion==2){assert(p.value.empty() && p.guard.empty());++traffic.compact;}
   else ++traffic.literal;
  }
 }
 if(t==CUSTOM_TETRA_PROPOSE || t==CUSTOM_SIMPLE_PROPOSE || t==CUSTOM_FORGET_PREPARE)
  proposals.emplace(m.customMessage().view,active);
 events.push_back({active,receiver,m});
 if(!advertiseVoteReferences && t==CUSTOM_FORGET_NATIVE)events.back().message.customMessage().dependencyVp=0;
}
struct Secret {NodeID id;NodeID getPublicKey()const{return id;}};
struct Config {std::string toStrKey(NodeID const&,bool)const{return {};} Secret NODE_SEED;bool SEND_CUSTOM_MESSAGE=false;std::set<NodeID> QUORUM_SET;};
struct Application {Config cfg;Config const& getConfig()const{return cfg;}};
struct VirtualTimer {std::function<void()> fn;std::chrono::milliseconds delay{};
 explicit VirtualTimer(Application&){} void cancel(){fn={};}
 void expires_from_now(std::chrono::milliseconds d){delay=d;}
 template<class F>void async_wait(F f,void(*)()){fn=f;}
 static void onFailureNoop(){}
};
struct LocalNode{template<class F>static void forAllNodes(std::set<NodeID> const&s,F fn){for(auto const& n:s)fn(n);}};
struct Peer {ForgetITWire forgetWire;using pointer=std::shared_ptr<Peer>;NodeID id;void sendMessage(std::shared_ptr<StellarMessage> m,bool=true,std::nullptr_t=nullptr){emit(id.ed25519()[31],*m);}};
namespace experiment {
bool TETRABFT_MODE=false,SIMPLE_IT_MODE=false,FORGET_IT_MODE=false,SIMPLE_IT_OPTIMISTIC=true,ITHS_MODE=false;
constexpr size_t NORMAL_PATH_WINDOW=64;
size_t SERVER_BATCH_SIZE=2;
constexpr uint64_t FORGET_IT_DELTA_MS=100,ITHS_BLOG_DELTA_MS=10;
constexpr bool LOCAL_BLOCK_PROFILE=false;
namespace blockProfile {
using Clock=std::chrono::steady_clock;
template<class... T>void startNodeProfile(T&&...){}
template<class... T>void record(T&&...){}
template<class... T>void executed(T&&...){}
template<class... T>void proposalSeen(T&&...){}
template<class... T>std::nullptr_t proposalSend(T&&...){return nullptr;}
bool sampled(Hash const&){return false;}
}
namespace ingressProfile {
struct WorkScope{explicit WorkScope(char const*){}};
bool history=false;
void identify(char const*){}
}
ClientOpWindow* activeWindow=nullptr;
ClientOpWindow& clientOpWindow(){return *activeWindow;}
struct BlockKey {uint64_t seq;Hash hash;bool operator<(BlockKey const& b)const{return std::tie(seq,hash)<std::tie(b.seq,b.hash);}};
bool g_clientListenerActive=false;
std::deque<TransactionBatch> input;
std::map<BlockKey,std::vector<ClientAck>> g_blockClientAcks;
std::map<std::string,std::string> g_kvStore;
void ackClientBatchesForBlock(uint64_t slot,Hash const& h){auto it=g_blockClientAcks.find({slot,h});if(it!=g_blockClientAcks.end()){for(auto a:it->second)++acked[a.batchId / SERVER_BATCH_SIZE + 1];g_blockClientAcks.erase(it);}}
}
class OverlayManagerImpl {public:
Application mApp;std::map<NodeID,Peer::pointer> peers;bool mShuttingDown=false;
auto const& getAuthenticatedPeers()const{return peers;}
'''

POST = r'''
using namespace stellar;using namespace stellar::experiment;
struct Replica {
 OverlayManagerImpl overlay;
 decltype(input) queue;
 decltype(g_blockClientAcks) acks;
 decltype(g_kvStore) kv;
 std::unique_ptr<ClientOpWindow> window=std::make_unique<ClientOpWindow>(SERVER_BATCH_SIZE);
 bool listener=true;
 void supply(){
  while(!input.empty()){
   auto const& batch=input.front();
   auto group=batch.transactions.front().txnId / SERVER_BATCH_SIZE;
   if(group>=2 && !window->executed(group-2))break;
   for(auto const& tx:batch.transactions){
    bool reply=overlay.mApp.cfg.SEND_CUSTOM_MESSAGE;
    auto status=window->insert(tx,{tx.txnId,{}},reply);
    if(reply && status==ClientOpWindow::Admission::Committed)++acked[group+1];
   }
   input.pop_front();
  }
 }
 void swap(){activeWindow=window.get();input.swap(queue);g_blockClientAcks.swap(acks);g_kvStore.swap(kv);std::swap(g_clientListenerActive,listener);}
};
TransactionBatch batch(uint64_t id){
 TransactionBatch b;
 auto start=(id-1)*SERVER_BATCH_SIZE;
 b.transactions={{start,"UPDATE x "+std::to_string(id),5,"client"},{start+1,"UPDATE y two",6,"client"}};
 for(size_t j=2;j<SERVER_BATCH_SIZE;++j)
  b.transactions.push_back({start+j,"UPDATE k"+std::to_string(j)+" value"+std::to_string(j),1650000000,"client"});
 return b;
}
struct Network {
 int n, ingress;
 int crashed=-1;
 std::vector<Replica> replicas;
 explicit Network(int mode,int count):n(count),ingress(n-1),replicas(n){
  TETRABFT_MODE=mode==0;SIMPLE_IT_MODE=mode==1||mode==2;FORGET_IT_MODE=mode==3;SIMPLE_IT_OPTIMISTIC=mode==1;ITHS_MODE=mode==4;
  voteTraffic.clear();events.clear();proposals.clear();acked.clear();fakeForgetNow=0;fakeITHSNow=1000;
  for(int id=0;id<n;++id){auto& r=replicas[id];auto& cfg=r.overlay.mApp.cfg;
   cfg.NODE_SEED.id=node(id);cfg.SEND_CUSTOM_MESSAGE=id==ingress;r.listener=true;
   for(int j=0;j<n;++j){cfg.QUORUM_SET.insert(node(j));if(j!=id){auto p=std::make_shared<Peer>();p->id=node(j);r.overlay.peers[node(j)]=p;}}
   r.overlay.initializeNormalPath();
  }
 }
 template<class F>void invoke(int id,F action){active=id;replicas[id].swap();replicas[id].supply();replicas[id].overlay.stageNormalClientWork();action(replicas[id].overlay);replicas[id].swap();active=-1;}
 void deliver(Delivery const& d){invoke(d.receiver,[&](auto& o){if(d.message.customMessage().msgType==CUSTOM_FORGET_NATIVE)o.handleForgetITMessage(d.message.customMessage(),node(d.sender),o.peers.at(node(d.sender))->forgetWire,{});else if(d.message.customMessage().msgType==CUSTOM_ITHS_BLOG)o.handleITHSBlogMessage(d.message.customMessage(),node(d.sender));else o.handleNormalMessage(d.message,node(d.sender));});}
 void enqueue(int count,int first=1){for(int id=0;id<n;++id)if(id!=crashed){for(int i=first;i<first+count;++i)replicas[id].queue.push_back(batch(i));invoke(id,[](auto&o){o.normalProp();});}}
 void fireTimers(){for(int id=0;id<n;++id){auto& o=replicas[id].overlay;if(o.mITHSBlogDeadline&&*o.mITHSBlogDeadline<=fakeITHSNow){assert(o.mITHSBlogTimer&&o.mITHSBlogTimer->fn);auto fn=o.mITHSBlogTimer->fn;o.mITHSBlogTimer->fn={};invoke(id,[&](auto&){fn();});}}}
 void drain(unsigned seed,bool holdFirstCommit=false,bool driveTimers=true){std::mt19937 rng(seed);size_t count=0;
  for(;;){
  while(!events.empty()){
   assert(++count<2000000);size_t k=rng()%events.size();
   // The Forget-IT benchmark learns its initial leader from instance 1;
   // preserve TCP's per-sender/receiver FIFO for that regression. Other paths
   // additionally tolerate arbitrary reordering across the entire queue.
   if(FORGET_IT_MODE||ITHS_MODE)for(size_t j=0;j<k;++j)if(events[j].sender==events[k].sender && events[j].receiver==events[k].receiver){k=j;break;}
   auto d=events[k];events.erase(events.begin()+k);
   if(d.sender==crashed || d.receiver==crashed)continue;
   if(holdFirstCommit && d.message.customMessage().msgType==CUSTOM_SIMPLE_COMMIT && d.message.customMessage().view==1)continue;
   deliver(d);if(rng()%7==0)deliver(d); // delayed and duplicate deliveries
  }
  // Deliver socket-reader wakeups after a commit opens the admission window.
  for(int id=0;id<n;++id)if(id!=crashed)invoke(id,[](auto& o){o.normalProp();});
  if(!events.empty())continue;
  if(!ITHS_MODE||!driveTimers)break;
  std::optional<uint64_t> next;
  for(auto const&r:replicas)if(r.overlay.mITHSBlogDeadline&&(!next||*r.overlay.mITHSBlogDeadline<*next))next=r.overlay.mITHSBlogDeadline;
  if(!next)break;assert(++count<2000000);fakeITHSNow=*next;fireTimers();
  }
 }
 void check(int batches){
  for(auto const& r:replicas){
   if(r.overlay.mNormalExecuted<uint64_t(batches)){std::cerr<<"stalled: executed="<<r.overlay.mNormalExecuted<<" expected="<<batches<<" tetra="<<TETRABFT_MODE<<" simple="<<SIMPLE_IT_MODE<<"\n";abort();}
   assert(r.kv.at("x")==std::to_string(batches));assert(r.acks.empty());
  }
  assert(acked.size()==size_t(batches));for(auto [id,count]:acked)assert(size_t(count)==SERVER_BATCH_SIZE);
  for(auto [slot,id]:proposals){
   int first=FORGET_IT_MODE?ingress:0;
   assert(id==(ITHS_MODE?ingress:int((first+slot-1)%n)));
  }
 }
};
void network(int mode,int n,unsigned seed,int batches){
 Network net(mode,n);net.enqueue(batches);net.drain(seed);net.check(batches);
 if(!TETRABFT_MODE)assert(proposals.size()==size_t(batches));
 for(auto const& r:net.replicas)assert(r.overlay.mNormalExecuted>=uint64_t(batches));
}
void forgetVoteTraffic(){
 SERVER_BATCH_SIZE=100;
 advertiseVoteReferences=false;
 network(3,49,47,2);
 auto fullBytes=voteTraffic.at({2,2}).bytes+voteTraffic.at({2,3}).bytes;
 advertiseVoteReferences=true;
 network(3,49,47,2);
 auto v1=voteTraffic.at({2,2}), v2=voteTraffic.at({2,3});
 assert(v1.compact && v1.literal && v1.literal+v1.compact==49*48);
 // A slow peer may still be negotiating reference support on its first votes.
 assert(v2.compact && v2.compact+v2.literal==49*48);
 auto compactBytes=v1.bytes+v2.bytes;
 assert(compactBytes<fullBytes);
 std::cout<<"49 replicas, second 100-transaction batch: "<<v1.compact<<"/"<<49*48
          <<" VOTE1 and "<<v2.compact<<"/"<<49*48<<" VOTE2 omit batch bytes. "
          <<"Serialized vote bytes: "<<fullBytes<<" literal, "<<compactBytes<<" compact.\n";
 SERVER_BATCH_SIZE=2;
}
void sequentialClients(int mode){
 Network net(mode,4);
 for(int id=1;id<=8;++id){net.enqueue(1,id);net.drain(id);assert(acked[id]==int(SERVER_BATCH_SIZE));for(auto const&r:net.replicas)assert(r.kv.at("x")==std::to_string(id));}
 assert(acked.size()==8);
}
void transitions(){
 // Tetra next leader proposes at vote eligibility, before current notarization.
 Network tetra(0,4);auto& o=tetra.replicas[1].overlay;
 tetra.invoke(1,[&](auto& s){
  auto& first=s.mNormalSlots[1];first.proposed=true;first.data=batch(1).serialize();first.digest=s.normalDigest(1,{},first.data);
  s.mNormalWork.emplace(1,batch(2).serialize());
  s.normalAdvance(1);assert(s.mNormalReady==1);assert(s.mNormalNotarized==0);assert(s.mNormalSlots.at(2).proposed);assert(!s.mNormalSlots.at(2).tetraVoted);
 });
 // Complete a four-block chain locally. Duplicate votes cannot notarize.
 tetra.invoke(1,[&](auto& s){
  for(uint64_t slot=1;slot<=4;++slot){auto& block=s.mNormalSlots[slot];block.proposed=true;block.data=batch(slot).serialize();block.parent=slot==1?Hash{}:s.mNormalSlots.at(slot-1).digest;block.digest=s.normalDigest(slot,block.parent,block.data);
   s.advanceTetraBFT(slot);assert(s.mNormalExecuted==0);
   block.tetraVotes.record(node(0),block.digest);block.tetraVotes.record(node(0),block.digest);assert(!s.advanceTetraBFT(slot));
   block.tetraVotes.record(node(2),block.digest);s.normalAdvance(slot);
   assert(s.mNormalExecuted==(slot==4?1u:0u));
  }
 });
 // Simple-IT delivers the parent through a committed child even when every
 // network COMMIT for round 1 is delayed (Figure 2 Deliver(Log(r))).
 for(int mode:{1,2}){Network simple(mode,4);simple.enqueue(2);simple.drain(29,true);simple.check(2);}
}
void rejectMalformed(){
 for(int mode:{0,1,2}){Network net(mode,4);
  net.invoke(2,[&](auto& s){
   StellarMessage msg;msg.type(CUSTOM_MESSAGE);auto& cm=msg.customMessage();cm.msgType=s.normalProposalType();cm.view=1;cm.vp=s.normalMetadata(1);cm.data=batch(1).serialize();cm.blockHash=s.normalDigest(1,{},cm.data);
   s.handleNormalMessage(msg,node(3));assert(s.mNormalSlots.empty()); // wrong leader
   cm.blockHash[0]^=1;s.handleNormalMessage(msg,node(0));assert(s.mNormalSlots.empty());
   cm.blockHash=s.normalDigest(1,{},cm.data);cm.bp[0]=1;s.handleNormalMessage(msg,node(0));assert(s.mNormalSlots.empty());
   cm.bp={};cm.data="invalid";cm.blockHash=s.normalDigest(1,{},cm.data);s.handleNormalMessage(msg,node(0));assert(s.mNormalSlots.empty());
  });assert(events.empty());
 }
}
void ithsNativeRotation(){
 Network net(4,4);net.enqueue(1);net.drain(1,false,false);
 assert(proposals.empty());assert(net.replicas[3].overlay.mITHSBlogDeadline==1020);
 fakeITHSNow=1019;net.fireTimers();assert(events.empty());
 fakeITHSNow=1020;net.fireTimers();
 // First leader fails to deliver its view-1 proposal; START/input has arrived.
 while(!events.empty()){
  auto d=events.front();events.erase(events.begin());ITHSBlogPacket p;
  std::vector<char>b(d.message.customMessage().data.begin(),d.message.customMessage().data.end());xdr::xdr_from_opaque(b,p);
  if(!(p.kind==2&&p.view==1))net.deliver(d);
 }
 assert(acked.empty());for(auto const&r:net.replicas)assert(r.overlay.mNormalExecuted==0);
 fakeITHSNow=1100;net.fireTimers();net.drain(2,false,false);
 for(auto const&r:net.replicas){assert(r.overlay.mNormalSlots.at(1).iths->view()==2);assert(r.overlay.mNormalSlots.at(1).iths->leader(2)==node(0));}
 fakeITHSNow=1119;net.fireTimers();assert(acked.empty());
 fakeITHSNow=1120;net.fireTimers();net.drain(3,false,false);
 assert(acked[1]==int(SERVER_BATCH_SIZE));assert(proposals.count({1,3})&&proposals.count({1,0}));
 for(auto const&r:net.replicas){assert(r.overlay.mNormalExecuted==1);assert(!r.overlay.mITHSBlogDeadline);assert(r.kv.at("x")=="1");}
 // A malformed or mismatched epoch cannot mutate this instance.
 net.invoke(0,[&](auto&o){CustomMessage bad;bad.msgType=CUSTOM_ITHS_BLOG;bad.view=2;bad.data="bad";o.handleITHSBlogMessage(bad,node(3));assert(!o.mNormalSlots.count(2));});
}
void forgetWireValues(){
 Network net(3,4);auto a=batch(1),b=batch(2);
 a.transactions[0].payload="UPDATE x "+std::string(60000,'a');
 b.transactions[0].payload="UPDATE x "+std::string(60000,'b');
 auto av=a.serialize(),bv=b.serialize();
 net.invoke(3,[&](auto&o){using C=ForgetITConsensus<NodeID>;o.sendForgetIT(1,{C::Vote2,2,C::Value::value(av),C::Value::value(bv)});});
 assert(!events.empty());auto const& cm=events.front().message.customMessage();assert(cm.data.size()>100000);
 ForgetITPacket p;std::vector<char> bytes(cm.data.begin(),cm.data.end());xdr::xdr_from_opaque(bytes,p);
 assert(p.value==av && p.guard==bv && p.view==2 && p.kind==3);
 net.invoke(0,[&](auto&o){CustomMessage broken;broken.msgType=CUSTOM_FORGET_NATIVE;broken.view=1;broken.data="bad";o.handleForgetITMessage(broken,node(3),o.peers.at(node(3))->forgetWire,{});assert(o.mNormalSlots.empty());});
}
void forgetWireReferences(){
 using C=ForgetITConsensus<NodeID>;
 Network net(3,4);
 auto other=batch(2);other.transactions[0].payload="UPDATE x alternate";
 auto a=C::Value::value(batch(2).serialize()), b=C::Value::value(other.serialize());
 auto& tx=net.replicas[0].overlay.peers.at(node(1))->forgetWire;
 auto& rx=net.replicas[1].overlay.peers.at(node(0))->forgetWire;
 auto send=[&](C::Message const& msg,int to=1){
  events.clear();
  net.invoke(0,[&](auto& o){o.sendForgetIT(2,msg);});
  auto it=std::find_if(events.begin(),events.end(),[&](auto const& d){return d.receiver==to;});
  assert(it!=events.end());return *it;
 };
 auto packet=[](Delivery const& d){
  auto const& data=d.message.customMessage().data;
  ForgetITPacket p;xdr::xdr_from_opaque(std::vector<char>(data.begin(),data.end()),p);return p;
 };
 tx.supportsReferences=true;
 auto first=send({C::Vote1,1,a,{}});assert(packet(first).value==a.data);net.deliver(first);
 auto repeated=send({C::Vote2,1,a,C::Value::safe()});
 assert(packet(repeated).wireVersion==2 && packet(repeated).value.empty());
 net.deliver(repeated);
 auto& received=net.replicas[1].overlay.mNormalSlots.at(2).forgetEarly;
 assert(received.back().second.value==a);
 auto different=send({C::Vote2,1,b,C::Value::safe()});
 assert(packet(different).wireVersion==1 && packet(different).value==b.data);
 net.deliver(different);assert(received.back().second.value==b);
 auto recovery=send({C::Vote2,2,b,b});
 assert(packet(recovery).value==b.data && packet(recovery).guard.empty());
 net.deliver(recovery);assert(received.back().second.guard==b);
 auto distinct=send({C::Vote2,2,b,a});assert(packet(distinct).guard==a.data);
 // An old peer never advertised support. A replacement connection also
 // needs a fresh binding even if it advertises support immediately.
 assert(packet(send({C::Vote2,1,a,C::Value::safe()},2)).value==a.data);
 tx={};rx={};tx.supportsReferences=true;
 received.clear();net.deliver(repeated);assert(received.empty() && !rx.received.bytes);
 assert(packet(send({C::Vote2,1,a,C::Value::safe()})).value==a.data);
}
void forgetNativeRotation(){
 Network net(3,4);net.enqueue(1);
 size_t steps=0;
 while(!events.empty()){
  assert(++steps<10000);auto d=events.front();events.erase(events.begin());
  ForgetITPacket p;std::vector<char> b(d.message.customMessage().data.begin(),d.message.customMessage().data.end());xdr::xdr_from_opaque(b,p);
  if(p.kind!=ForgetITConsensus<NodeID>::Vote1)net.deliver(d);
 }
 for(auto const&r:net.replicas)assert(r.overlay.mNormalExecuted==0);
 fakeForgetNow=300;for(int id=0;id<4;++id)net.invoke(id,[](auto&o){o.tickForgetIT();});net.drain(81);
 fakeForgetNow=400;for(int id=0;id<4;++id)net.invoke(id,[](auto&o){o.tickForgetIT();});net.drain(82);
 for(auto const&r:net.replicas){assert(r.overlay.mNormalExecuted==1);assert(r.overlay.mNormalSlots.at(1).forget->state().view==2);assert(r.kv.at("x")=="1");}
 assert(acked[1]==int(SERVER_BATCH_SIZE));assert(proposals.count({1,3}) && proposals.count({1,0}));
}
void forgetSilentBatchLeader(){
 Network net(3,4);
 net.enqueue(1);net.drain(81);net.check(1);
 // Ingress 3 accepts the next batch, but replica 0 crashes before PREPARE.
 net.crashed=0;
 net.enqueue(1,2);net.drain(82);
 assert(acked.size()==1);

 for(unsigned time=100;time<=2000 && acked.size()<2;time+=100){
  fakeForgetNow=time;
  for(int id=1;id<4;++id)net.invoke(id,[](auto& o){o.tickForgetIT();});
  net.drain(time);
 }
 assert(acked.size()==2 && acked.at(2)==int(SERVER_BATCH_SIZE));
 assert(!proposals.count({2,0}) && proposals.count({2,1}));
 for(int id=1;id<4;++id){
  auto const& r=net.replicas[id];
  assert(r.overlay.mNormalExecuted==2 && r.kv.at("x")=="2");
 }
}
int main(){
 forgetWireReferences();forgetVoteTraffic();forgetSilentBatchLeader();transitions();rejectMalformed();forgetNativeRotation();forgetWireValues();ithsNativeRotation();
 for(int mode=0;mode<5;++mode){sequentialClients(mode);for(int n:{4,7,8}){if(mode==3 && n==8)continue;for(unsigned seed=0;seed<10;++seed)network(mode,n,seed,2*n+3);}network(mode,4,99,140);}
 std::cout<<"Adapter simulations passed, including 49-replica Forget-IT direct client delivery; native TetraBFT/Simple-IT rotation and overlap, Forget-IT/IT-HS native view-change wire and timer tests, full lock/guard payloads, duplicate/reordered delivery, bounded retention, single outstanding batch, empty-chain drain, exactly-once ACKs, malformed proposals.\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    header = (ROOT / 'src/overlay/OverlayManagerImpl.h').read_text()
    fields = header[header.index('    void initializeNormalPath();'):
                    header.index('    struct PbftRuntime;')]
    body = '\n'.join(strip(f'src/overlay/experiments/{name}.cpp') for name in
                     ('NormalPathProtocol', 'TetraBFT', 'SimpleIT', 'ForgetIT', 'ITHS'))
    # Substitute only the clock, leaving the production state machine and wire
    # decoder/encoder intact for deterministic timeout tests.
    clock_start = body.index('uint64_t\nforgetNow()')
    clock_end = body.index('\n}', clock_start) + 2
    body = body[:clock_start] + 'uint64_t forgetNow(){return fakeForgetNow;}\n' + body[clock_end:]
    clock_start = body.index('uint64_t\nithsBlogNow()')
    clock_end = body.index('\n}', clock_start) + 2
    body = body[:clock_start] + 'uint64_t ithsBlogNow(){return fakeITHSNow;}\n' + body[clock_end:]
    source = PRE + fields + '\n};\n}\n' + body + POST
    with tempfile.TemporaryDirectory(prefix='stellar-multishot-') as tmp:
        cpp, exe = Path(tmp) / 'test.cpp', Path(tmp) / 'test'
        cpp.write_text(source)
        flags = ['-O1', '-g', '-fsanitize=address,undefined',
                 '-fno-omit-frame-pointer'] if args.sanitize else ['-O2']
        subprocess.run(['g++', '-std=c++17', *flags, '-I.', '-Isrc',
                        '-Isrc/protocol-curr', '-Ilib/xdrpp', str(cpp),
                        'lib/xdrpp/xdrpp/marshal.cc', '-lcrypto', '-o', str(exe)], cwd=ROOT, check=True)
        subprocess.run([str(exe)], check=True,
                       env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    main()
