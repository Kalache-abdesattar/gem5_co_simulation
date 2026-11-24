// Copyright (c) 2025-2026 Abdesattar Kalache <abdesattar.kalache@tuni.fi>
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

// RtlHomeProxy — the RTL HN-F, as the home node of gem5's CHI caches.
// doc/hnf_cosim_plan.md.
//
// Every RN-F cache has this as its downstream destination. What an RN-F sends
// goes on one channel, RnfTlmChannel's TLM2 sockets, with the RN-F's own
// SrcID, and what comes back goes to the RN-F its TgtID names; what is at the
// other side of the sockets (ChiShmHome: the RTL) is nothing to do with this.
// With snf_in_gem5 it is also the requester of gem5's memory controllers, for
// the home's parent link.
//
// gem5's CHI messages have no transaction IDs worth the name (they match by
// address), so the TxnIDs and DBIDs of the real protocol are kept here.
//
// gem5's caches are not quite CHI RN-Fs, and the difference is made up here:
//  - they know only SnpShared, SnpUnique, SnpCleanInvalid and SnpOnce, have no
//    answer to a snoop of a line they do not have, or to a SnpShared of one
//    they have Shared, and want to be told if a request became stale by a
//    snoop. So what each has of each line is tracked, from what it is given
//    and what it answers; snoops it could not answer are answered for it.
//  - their input buffers take any number of messages. Every flit from the HN-F
//    has taken a slot (chi_hnf_ipc.hh); it goes with the message made of the
//    flit, and is freed when the cache takes that out of its buffer, or at once
//    if no message is made.
//  - a PCrdGrant is for an address, where CHI's is for the node: it goes to
//    the oldest request of that RN-F refused with its PCrdType.
//
// Home image. Every write of an RN-F's to the HN-F passes here, so the latest
// value of each line at the home is known (`home`): it answers gem5's
// functional reads, for which the RTL cannot be asked, and every CompData of a
// coherent read is compared with it.

#ifndef __CHI_VIP_RTL_HOME_PROXY_HH__
#define __CHI_VIP_RTL_HOME_PROXY_HH__

#include <array>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "RnfTlmChannel.hh"
#include "base/statistics.hh"
#include "mem/ruby/protocol/CHI/CHIDataMsg.hh"
#include "mem/ruby/protocol/CHI/CHIDataType.hh"
#include "mem/ruby/protocol/CHI/CHIRequestMsg.hh"
#include "mem/ruby/protocol/CHI/CHIRequestType.hh"
#include "mem/ruby/protocol/CHI/CHIResponseMsg.hh"
#include "mem/ruby/protocol/CHI/CHIResponseType.hh"
#include "mem/ruby/protocol/chi/generic/CHIGenericController.hh"
#include "params/FuncProbe.hh"
#include "params/RtlHomeProxy.hh"
#include "sim/sim_object.hh"

namespace gem5
{
namespace ruby
{

class RtlHomeProxy : public CHIGenericController, public RnfTlmChannel::User
{
  public:
    PARAMS(RtlHomeProxy);
    RtlHomeProxy(const Params &p);
    void init() override;

    int errorCount() { return errors; }
    uint64_t peek(Addr addr);

    // ---- from the sockets
    void recvRsp(const chi_ipc::HnfRsp &m) override;
    void recvDat(const chi_ipc::HnfDat &m) override;
    void recvSnp(const chi_ipc::HnfSnp &m) override;
    void recvMemReq(const chi_ipc::HnfReq &m) override;
    void recvMemDat(const chi_ipc::HnfDat &m) override;

    AccessPermission getAccessPermission(const Addr &addr) override;
    void functionalRead(const Addr &addr, Packet *pkt,
                        WriteMask &mask) override;
    int functionalWrite(const Addr &addr, Packet *pkt) override;

  protected:
    bool recvRequestMsg(const CHIRequestMsg *msg) override;
    bool recvSnoopMsg(const CHIRequestMsg *msg) override;
    bool recvResponseMsg(const CHIResponseMsg *msg) override;
    bool recvDataMsg(const CHIDataMsg *msg) override;

  private:
    using Line = std::array<uint8_t, 64>;

    // ---- RN-Fs -------------------------------------------------------------
    enum class Copy { I, SC, U };       // what an RN-F has of a line

    struct Txn                          // a request, by its TxnID
    {
        CHI::CHIRequestType type;
        Addr line;
        Addr accAddr;
        int accSize;
        chi_ipc::HnfReq flit;           // as sent, for a retry
        bool refused = false;           // RetryAck'd, not granted
        bool granted = false;           // PCrdGrant passed on, not re-sent
        uint8_t pcrdType = 0;
        bool haveDbid = false;          // write or CopyBack: data may go
        int dbid = 0;
        int dataTgt = 0;
        bool compDone = false;          // write: its Comp has come
        bool wantAck = false;           // completed, CompAck due
        bool acked = false;             // ... come, with data still to come
        bool dataDone = false;
        int bytes = 0;                  // write data gathered, or read beats
        Line buf{};
        std::array<bool, 64> be{};
        uint64_t seq = 0;
    };

    struct Snoop                        // to an RN-F, until it answers
    {
        int txn;
        uint8_t opcode;                 // as the HN-F sent it
        bool asOnce = false;            // sent as SnpOnce
        int bytes = 0;                  // of data so far
    };

    struct Rnf
    {
        MachineID mid;
        uint16_t nid;
        std::unordered_map<Addr, Copy> copy;
        std::map<int, Txn> txns;
        std::map<Addr, Snoop> snoops;
        int nextTxn = 0;
        std::map<int, int> earlyGrants; // PCrdGrants ahead of their RetryAck
        Copy has(Addr a) const;
    };
    std::vector<Rnf> rnfs;
    std::unordered_map<int, int> rnfOf;  // by MachineID.num: all are caches
    std::unordered_map<int, int> rnfOfNid;
    uint64_t seqCtr = 0;

    int rnfIndex(const MachineID &m, const char *what) const;
    Txn &findTxn(Rnf &r, int txn, const char *what);
    void endTxn(Rnf &r, int txn);

    // ---- the SN-F, with snf_in_gem5 -----------------------------------------
    struct MemTxn
    {
        chi_ipc::HnfReq flit;
        Addr line;
        bool write = false;
        bool refused = false;
        bool haveDbid = false;
        int dbid = 0;
        int bytes = 0;
    };
    std::list<MemTxn> memTxns;          // oldest first
    int nextDbid = 0;
    MachineID memFor(Addr line) const;
    void memResponse(const CHIResponseMsg *msg);
    void memReadData(const CHIDataMsg *msg);

    // ---- the channel -----------------------------------------------------------
    RnfTlmChannel &channel;
    const int hnfNid, hnfUpNid, snfNid;
    const bool snfInGem5;

    void pushRsp(Rnf &r, int opcode, int txn, int tgt, int resp);
    void pushDat(Rnf &r, int opcode, int txn, int tgt, int resp, Addr line,
                 int first, const Line &d, const std::array<bool, 64> *be);

    // A flit's slot: freed when the last reference goes.
    struct SlotHold
    {
        RtlHomeProxy &p;
        int nid;
        chi_ipc::HnfSlotCh ch;
        ~SlotHold() { p.freeSlot(nid, ch); }
    };
    using Slot = std::shared_ptr<SlotHold>;
    Slot slot(int nid, chi_ipc::HnfSlotCh ch);
    void freeSlot(int nid, chi_ipc::HnfSlotCh ch);
    // A message that keeps its flit's slot for as long as it exists.
    template <typename M> std::shared_ptr<M> makeMsg(Slot s);

    void answerSnoop(Rnf &r, Addr line, const Snoop &s, int resp);
    void grant(Rnf &r, Txn &t, Slot s);
    void sendWriteData(Rnf &r, Txn &t);

    // To a Ruby buffer, at the next clock edge: a flit may come between two.
    void put(MessageBuffer *b, MsgPtr m);
    void toRsp(Rnf &r, CHI::CHIResponseType type, Addr line, int dbid,
               bool stale, Slot s);

    // ---- the home image ------------------------------------------------------------
    std::unordered_map<Addr, Line> home;
    // Bytes gem5 wrote functionally while the RTL may hold the line: put over
    // what the RTL returns until an RN-F has written the line back with them.
    struct Patch { Line d; std::array<bool, 64> on{}; };
    std::unordered_map<Addr, Patch> patches;
    bool ended = false;                     // a tohost line has been touched
    std::unordered_map<Addr, bool> seen;    // lines ever asked of the HN-F
    Line memoryLine(Addr line);
    Line &homeLine(Addr line);
    void wrote(Addr line, const Line &d, const std::array<bool, 64> &be);
    void checkRead(Rnf &r, const Txn &t, const Line &d);

    int errors = 0;
    void error(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

    struct ProxyStats : public statistics::Group
    {
        ProxyStats(statistics::Group *parent);
        statistics::Vector requests;    // by CHIRequestType
        statistics::Scalar snoops, snoopsAnswered, snoopData, retries,
            stale, checked, funcReads, funcPatches, memReads, memWrites;
    } pstats;
};

// The 8 bytes at an address, as a functional read of gem5's finds them.
uint64_t funcPeek(RubySystem *rs, Addr addr);

class FuncProbe : public SimObject
{
  public:
    PARAMS(FuncProbe);
    FuncProbe(const Params &p) : SimObject(p) {}
    uint64_t peek(Addr a) { return funcPeek(params().ruby_system, a); }
};

} // namespace ruby
} // namespace gem5

#endif // __CHI_VIP_RTL_HOME_PROXY_HH__
