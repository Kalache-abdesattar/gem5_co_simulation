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

#include "RtlHomeProxy.hh"

#include <cstdarg>
#include <cstring>

#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/RtlHome.hh"
#include "mem/physical.hh"
#include "mem/ruby/network/MessageBuffer.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"

namespace gem5
{
namespace ruby
{

using namespace CHI;
using namespace chi_ipc;

namespace
{

// CHI encodings, as chi-hnf's chi_pkg.sv
enum : uint8_t
{
    REQ_ReadShared = 0x01, REQ_ReadClean = 0x02, REQ_ReadOnce = 0x03,
    REQ_ReadNoSnp = 0x04, REQ_ReadUnique = 0x07, REQ_CleanUnique = 0x0b,
    REQ_Evict = 0x0d, REQ_WriteEvictFull = 0x15, REQ_WriteCleanFull = 0x17,
    REQ_WriteUniquePtl = 0x18, REQ_WriteUniqueFull = 0x19,
    REQ_WriteBackFull = 0x1b, REQ_WriteNoSnpPtl = 0x1c,
    REQ_WriteNoSnpFull = 0x1d, REQ_ReadNotSharedDirty = 0x26
};
enum : uint8_t
{
    RSP_SnpResp = 1, RSP_CompAck = 2, RSP_RetryAck = 3, RSP_Comp = 4,
    RSP_CompDBIDResp = 5, RSP_DBIDResp = 6, RSP_PCrdGrant = 7
};
enum : uint8_t
{
    DAT_SnpRespData = 1, DAT_CopyBackWrData = 2, DAT_NonCopyBackWrData = 3,
    DAT_CompData = 4
};
enum : uint8_t
{
    SNP_SnpShared = 1, SNP_SnpClean = 2, SNP_SnpNotSharedDirty = 4,
    SNP_SnpUnique = 7, SNP_SnpCleanInvalid = 9, SNP_SnpMakeInvalid = 10
};
enum : uint8_t
{
    R_I = 0, R_SC = 1, R_UC = 2, R_SD = 3, R_I_PD = 4, R_SC_PD = 5,
    R_UD_PD = 6, R_SD_PD = 7
};

const uint8_t ATTR_WB = 0xd;    // allocate, cacheable, early acknowledge
const int BEAT = 32;            // bytes, the HN-F's DataWidth

bool
isCopyBack(CHIRequestType t)
{
    return t == CHIRequestType_WriteBackFull ||
           t == CHIRequestType_WriteEvictFull ||
           t == CHIRequestType_WriteCleanFull;
}

bool
isWriteUnique(CHIRequestType t)
{
    return t == CHIRequestType_WriteUniquePtl ||
           t == CHIRequestType_WriteUniqueFull;
}

bool
isRead(CHIRequestType t)
{
    return t == CHIRequestType_ReadShared || t == CHIRequestType_ReadClean ||
           t == CHIRequestType_ReadNotSharedDirty ||
           t == CHIRequestType_ReadUnique || t == CHIRequestType_ReadOnce;
}

} // anonymous namespace

RtlHomeProxy::ProxyStats::ProxyStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(requests, "Requests from the RN-Fs, by type"),
      ADD_STAT(snoops, "Snoops from the HN-F"),
      ADD_STAT(snoopsAnswered, "Snoops answered here, the RN-F could not"),
      ADD_STAT(snoopData, "Snoops answered with data"),
      ADD_STAT(retries, "Requests the HN-F refused"),
      ADD_STAT(stale, "Completions of requests a snoop made stale"),
      ADD_STAT(checked, "Reads whose data was compared"),
      ADD_STAT(funcReads, "Functional reads answered from the home image"),
      ADD_STAT(funcPatches, "Functional writes to lines the RTL may hold"),
      ADD_STAT(memReads, "Reads of gem5's memory for the HN-F"),
      ADD_STAT(memWrites, "Writes of gem5's memory for the HN-F")
{
    requests.init(CHIRequestType_NUM).flags(statistics::nozero |
                                            statistics::total);
    for (int i = 0; i < CHIRequestType_NUM; ++i)
        requests.subname(i, CHIRequestType_to_string(
            static_cast<CHIRequestType>(i)));
}

RtlHomeProxy::RtlHomeProxy(const Params &p)
    : CHIGenericController(p), channel(*p.channel), hnfNid(p.hnf_nid),
      hnfUpNid(p.hnf_up_nid), snfNid(p.snf_nid), snfInGem5(p.snf_in_gem5),
      pstats(this)
{
    fatal_if(cacheLineSize != 64, "%s: the HN-F has 64-byte lines", name());
    fatal_if(dataChannelSize != BEAT,
             "%s: data_channel_size must be the HN-F's %d bytes", name(),
             BEAT);
    fatal_if(p.rnf_versions.size() != p.rnf_nids.size(),
             "%s: %d RN-Fs, %d node IDs", name(), p.rnf_versions.size(),
             p.rnf_nids.size());
    channel.setUser(this);
}

void
RtlHomeProxy::init()
{
    CHIGenericController::init();
    const auto &p = params();
    for (size_t i = 0; i < p.rnf_versions.size(); ++i) {
        rnfs.emplace_back();
        rnfs.back().mid = MachineID{MachineType_Cache,
                                    (NodeID)p.rnf_versions[i]};
        rnfs.back().nid = p.rnf_nids[i];
        rnfOf[rnfs.back().mid.getNum()] = i;
        rnfOfNid[rnfs.back().nid] = i;
    }
}

void
RtlHomeProxy::error(const char *fmt, ...)
{
    char buf[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    if (++errors <= 20)
        warn("%s: [%llu] ERROR %s", name(), curTick(), buf);
}

void
RtlHomeProxy::pushRsp(Rnf &r, int opcode, int txn, int tgt, int resp)
{
    HnfRsp m{};
    m.f.opcode = opcode;
    m.f.txn_id = txn;
    m.f.src_id = r.nid;
    m.f.tgt_id = tgt;
    m.f.resp = resp;
    channel.sendRsp(m);
}

// One flit: the 32 bytes from `first`.
void
RtlHomeProxy::pushDat(Rnf &r, int opcode, int txn, int tgt, int resp,
                      Addr line, int first, const Line &d,
                      const std::array<bool, 64> *be)
{
    HnfDat m{};
    m.f.addr = line;
    m.f.opcode = opcode;
    m.f.txn_id = txn;
    m.f.src_id = r.nid;
    m.f.tgt_id = tgt;
    m.f.resp = resp;
    m.f.data_id = first / 16;
    m.f.data_len = BEAT;
    for (int i = first; i < first + BEAT; ++i) {
        bool on = !be || (*be)[i];
        m.f.data[i] = on ? d[i] : 0;
        m.f.be[i] = on ? 0xff : 0;
    }
    channel.sendDat(m);
}

// ======================================================================
// Bookkeeping
// ======================================================================

RtlHomeProxy::Copy
RtlHomeProxy::Rnf::has(Addr a) const
{
    auto i = copy.find(a);
    return i == copy.end() ? Copy::I : i->second;
}

int
RtlHomeProxy::rnfIndex(const MachineID &m, const char *what) const
{
    auto i = rnfOf.find(m.getNum());
    panic_if(m.getType() != MachineType_Cache || i == rnfOf.end(),
             "%s: %s from %s, which is no RN-F", name(), what,
             MachineIDToString(m));
    return i->second;
}

RtlHomeProxy::Txn &
RtlHomeProxy::findTxn(Rnf &r, int txn, const char *what)
{
    auto i = r.txns.find(txn);
    panic_if(i == r.txns.end(), "%s: %s for RN-F %d's TxnID %d, not in use",
             name(), what, r.nid, txn);
    return i->second;
}

void
RtlHomeProxy::endTxn(Rnf &r, int txn)
{
    r.txns.erase(txn);
}

// The line as it is in gem5's memory.
RtlHomeProxy::Line
RtlHomeProxy::memoryLine(Addr line)
{
    for (const auto &e : params().system->getPhysMem().getBackingStore())
        if (e.inAddrMap && e.range.contains(line)) {
            Line l;
            memcpy(l.data(), e.pmem + (line - e.range.start()), 64);
            return l;
        }
    panic("%s: %#x is in no memory", name(), line);
}

RtlHomeProxy::Line &
RtlHomeProxy::homeLine(Addr line)
{
    auto i = home.find(line);
    if (i == home.end())
        i = home.emplace(line, memoryLine(line)).first;
    return i->second;
}

// Bytes of a line arriving at the HN-F from an RN-F.
void
RtlHomeProxy::wrote(Addr line, const Line &d, const std::array<bool, 64> &be)
{
    Line &h = homeLine(line);
    auto p = patches.find(line);
    for (int i = 0; i < 64; ++i)
        if (be[i]) {
            h[i] = d[i];
            if (p != patches.end())
                p->second.on[i] = false;
        }
}

void
RtlHomeProxy::checkRead(Rnf &r, const Txn &t, const Line &d)
{
    // ReadOnce is over at the HN-F once it is sent: a write may have passed
    // it. A write past the caches may be on its way in.
    if (t.type == CHIRequestType_ReadOnce)
        return;
    for (auto &o : rnfs)
        for (auto &x : o.txns)
            if (x.second.line == t.line && isWriteUnique(x.second.type))
                return;
    pstats.checked++;
    const Line &h = homeLine(t.line);
    if (h != d) {
        int b = 0;
        while (h[b] == d[b]) ++b;
        error("RN-F %d %s of %#llx: byte %d is %02x, last written %02x",
              r.nid, CHIRequestType_to_string(t.type).c_str(),
              (unsigned long long)t.line, b, d[b], h[b]);
    }
}

// ======================================================================
// From gem5's RN-Fs (and memory controllers)
// ======================================================================

bool
RtlHomeProxy::recvRequestMsg(const CHIRequestMsg *msg)
{
    const CHIRequestType type = msg->gettype();
    const Addr line = msg->getaddr() & ~Addr(63);
    Rnf &r = rnfs[rnfIndex(msg->getrequestor(), "a request")];

    // A refused request, sent again with its credit.
    if (!msg->getallowRetry()) {
        for (auto &t : r.txns)
            if (t.second.granted && t.second.line == line &&
                t.second.type == type) {
                t.second.granted = false;
                t.second.flit.f.allow_retry = 0;
                t.second.flit.f.pcrd_type = t.second.pcrdType;
                channel.sendReq(t.second.flit);
                return true;
            }
        panic("%s: %s of %#x from RN-F %d without AllowRetry or a credit",
              name(), CHIRequestType_to_string(type), line, r.nid);
    }

    Txn t;
    t.type = type;
    t.line = line;
    t.accAddr = msg->getaccAddr();
    t.accSize = msg->getaccSize();
    t.seq = seqCtr++;
    uint8_t op = 0;
    bool ack = false;
    Addr addr = line;
    int size = 6;
    switch (type) {
      case CHIRequestType_ReadShared:   op = REQ_ReadShared; ack = true; break;
      case CHIRequestType_ReadClean:    op = REQ_ReadClean; ack = true; break;
      case CHIRequestType_ReadNotSharedDirty:
        op = REQ_ReadNotSharedDirty;
        ack = true;
        break;
      case CHIRequestType_ReadUnique:   op = REQ_ReadUnique; ack = true; break;
      // gem5's caches acknowledge every read's data.
      case CHIRequestType_ReadOnce:     op = REQ_ReadOnce; ack = true; break;
      case CHIRequestType_CleanUnique:  op = REQ_CleanUnique; ack = true; break;
      case CHIRequestType_Evict:        op = REQ_Evict; break;
      case CHIRequestType_WriteBackFull: op = REQ_WriteBackFull; break;
      case CHIRequestType_WriteEvictFull: op = REQ_WriteEvictFull; break;
      case CHIRequestType_WriteCleanFull: op = REQ_WriteCleanFull; break;
      case CHIRequestType_WriteUniqueFull: op = REQ_WriteUniqueFull; break;
      case CHIRequestType_WriteUniquePtl:
        {
            op = REQ_WriteUniquePtl;
            // The smallest aligned transfer with all its bytes.
            panic_if(t.accSize <= 0 ||
                     (t.accAddr & ~Addr(63)) !=
                     ((t.accAddr + t.accSize - 1) & ~Addr(63)),
                     "%s: WriteUniquePtl of %#x, %d bytes", name(), t.accAddr,
                     t.accSize);
            size = 0;
            while ((t.accAddr >> size) !=
                   ((t.accAddr + t.accSize - 1) >> size))
                ++size;
            addr = t.accAddr & ~((Addr(1) << size) - 1);
            break;
        }
      default:
        panic("%s: RN-F %d sends %s of %#x, which this HN-F is not given",
              name(), r.nid, CHIRequestType_to_string(type), line);
    }
    int txn = r.nextTxn;
    while (r.txns.count(txn))
        txn = (txn + 1) & 0xff;
    r.nextTxn = (txn + 1) & 0xff;
    panic_if(r.txns.size() >= 256, "%s: RN-F %d has no TxnID left", name(),
             r.nid);

    t.flit = HnfReq{};
    auto &f = t.flit.f;
    f.addr = addr;
    f.opcode = op;
    f.txn_id = txn;
    f.src_id = r.nid;
    f.tgt_id = hnfNid;
    f.allow_retry = 1;
    f.mem_attr = ATTR_WB;
    f.size = size;
    f.exp_comp_ack = ack;
    // One Security state in the RTL: gem5's NS would split a line in two.
    t.flit.snp_attr = 1;
    DPRINTF(RtlHome, "req RN-F %d txn %d %s %#x size %d\n", r.nid, txn,
            CHIRequestType_to_string(type), addr, size);
    pstats.requests[type]++;
    seen[line] = true;
    for (Addr a : params().tohost)
        if ((a & ~Addr(63)) == line && !ended) {
            ended = true;
            exitSimLoop(csprintf("tohost %#x", a));
        }
    channel.sendReq(t.flit);
    r.txns.emplace(txn, t);
    return true;
}

bool
RtlHomeProxy::recvSnoopMsg(const CHIRequestMsg *msg)
{
    panic("%s: a snoop, to the home", name());
}

bool
RtlHomeProxy::recvResponseMsg(const CHIResponseMsg *msg)
{
    const CHIResponseType type = msg->gettype();
    const Addr line = msg->getaddr() & ~Addr(63);

    switch (type) {
      case CHIResponseType_CompDBIDResp:
      case CHIResponseType_RetryAck:
      case CHIResponseType_PCrdGrant:
      case CHIResponseType_ReadReceipt:
        memResponse(msg);
        return true;
      default:
        break;
    }

    Rnf &r = rnfs[rnfIndex(msg->getresponder(), "a response")];
    if (type == CHIResponseType_CompAck) {
        // The oldest of the line's: a request of its own may be behind it.
        int best = -1;
        for (auto &t : r.txns)
            if (t.second.line == line && t.second.wantAck &&
                !t.second.acked && (best < 0 || t.second.seq < r.txns[best].seq))
                best = t.first;
        panic_if(best < 0, "%s: CompAck from RN-F %d for %#x, none due",
                 name(), r.nid, line);
        Txn &t = r.txns[best];
        // The cache acknowledges the first data message; the HN-F hears it
        // once the last has been delivered.
        if (isRead(t.type) && t.bytes < 64) {
            t.acked = true;
            return true;
        }
        pushRsp(r, RSP_CompAck, t.dbid, t.dataTgt, 0);
        endTxn(r, best);
        return true;
    }

    auto s = r.snoops.find(line);
    panic_if(s == r.snoops.end(), "%s: %s from RN-F %d for %#x, not snooped",
             name(), CHIResponseType_to_string(type), r.nid, line);
    int resp = 0;
    switch (type) {
      case CHIResponseType_SnpResp_I:  resp = R_I; break;
      case CHIResponseType_SnpResp_SC: resp = R_SC; break;
      default:
        panic("%s: %s from RN-F %d", name(), CHIResponseType_to_string(type),
              r.nid);
    }
    r.copy[line] = resp == R_I ? Copy::I : Copy::SC;
    Snoop snp = s->second;
    r.snoops.erase(s);
    pushRsp(r, RSP_SnpResp, snp.txn, hnfNid, resp);
    return true;
}

bool
RtlHomeProxy::recvDataMsg(const CHIDataMsg *msg)
{
    const CHIDataType type = msg->gettype();
    const Addr line = msg->getaddr() & ~Addr(63);

    if (type == CHIDataType_CompData_UC) {
        memReadData(msg);
        return true;
    }

    // Which RN-F, and for what, as the data messages of a CopyBack and of a
    // snoop say; a write's is found by its address.
    Rnf &r = rnfs[rnfIndex(msg->getresponder(), "data")];
    const WriteMask &mask = msg->getbitMask();
    Line d{};
    std::array<bool, 64> be{};
    int first = -1, count = 0;
    for (int i = 0; i < 64; ++i)
        if (mask.test(i)) {
            d[i] = msg->getdataBlk().getByte(i);
            be[i] = true;
            if (first < 0)
                first = i;
            ++count;
        }

    int resp = -1;
    bool pd = false;
    Copy left = Copy::I;
    switch (type) {
      case CHIDataType_SnpRespData_I:     resp = R_I; break;
      case CHIDataType_SnpRespData_I_PD:  resp = R_I_PD; pd = true; break;
      case CHIDataType_SnpRespData_SC:    resp = R_SC; left = Copy::SC; break;
      case CHIDataType_SnpRespData_SC_PD:
        resp = R_SC_PD;
        pd = true;
        left = Copy::SC;
        break;
      default: break;
    }
    if (resp >= 0) {
        panic_if(count != BEAT || first % BEAT,
                 "%s: a snoop response of %d bytes", name(), count);
        auto s = r.snoops.find(line);
        panic_if(s == r.snoops.end(),
                 "%s: %s from RN-F %d for %#x, not snooped", name(),
                 CHIDataType_to_string(type), r.nid, line);
        Snoop &snp = s->second;
        snp.bytes += count;
        const bool last = snp.bytes == 64;
        r.copy[line] = left;
        if (snp.opcode == SNP_SnpMakeInvalid) {
            // CHI has no data here, whatever gem5's cache thinks; the line is
            // about to be overwritten.
            if (last)
                pushRsp(r, RSP_SnpResp, snp.txn, hnfNid, R_I);
        } else {
            if (pd)
                wrote(line, d, be);
            pushDat(r, DAT_SnpRespData, snp.txn, hnfNid, resp, line,
                    first, d, nullptr);
        }
        if (last) {
            pstats.snoopData++;
            r.snoops.erase(s);
        }
        return true;
    }

    switch (type) {
      case CHIDataType_CBWrData_I:     resp = R_I; break;
      case CHIDataType_CBWrData_UC:    resp = R_UC; left = Copy::U; break;
      case CHIDataType_CBWrData_SC:    resp = R_SC; left = Copy::SC; break;
      case CHIDataType_CBWrData_UD_PD:
        resp = R_UD_PD;
        pd = true;
        left = Copy::U;
        break;
      case CHIDataType_CBWrData_SD_PD:
        resp = R_SD_PD;
        pd = true;
        left = Copy::SC;
        break;
      default: break;
    }
    for (auto &x : r.txns) {
        Txn &t = x.second;
        if (t.line != line || !t.haveDbid || t.dataDone)
            continue;
        if (resp >= 0 ? !isCopyBack(t.type) : !isWriteUnique(t.type))
            continue;
        if (resp >= 0) {
            panic_if(count != BEAT || first % BEAT,
                     "%s: CopyBack data of %d bytes", name(), count);
            if (pd)
                wrote(line, d, be);
            static const std::array<bool, 64> none{};
            pushDat(r, DAT_CopyBackWrData, t.dbid, t.dataTgt, resp, line,
                    first, d, resp == R_I ? &none : nullptr);
            t.bytes += count;
            if (t.bytes == 64) {
                r.copy[line] = t.type == CHIRequestType_WriteCleanFull
                                   ? left : Copy::I;
                endTxn(r, x.first);
            }
            return true;
        }
        panic_if(type != CHIDataType_NCBWrData, "%s: %s from RN-F %d", name(),
                 CHIDataType_to_string(type), r.nid);
        for (int i = 0; i < 64; ++i)
            if (be[i]) {
                t.buf[i] = d[i];
                t.be[i] = true;
            }
        t.bytes += count;
        if (t.bytes == t.accSize)
            sendWriteData(r, t);
        return true;
    }
    panic("%s: %s from RN-F %d for %#x, no write waiting for it", name(),
          CHIDataType_to_string(type), r.nid, line);
}

// A WriteUnique's data, once it is all here.
void
RtlHomeProxy::sendWriteData(Rnf &r, Txn &t)
{
    wrote(t.line, t.buf, t.be);
    const int size = t.flit.f.size;
    int first = size >= 6 ? 0 : (int)(t.flit.f.addr & 63) & ~(BEAT - 1);
    int last = size >= 6 ? 64 : first + BEAT;
    for (int b = first; b < last; b += BEAT)
        pushDat(r, DAT_NonCopyBackWrData, t.dbid, t.dataTgt, R_I, t.line, b,
                t.buf, &t.be);
    t.dataDone = true;
    if (t.compDone)
        endTxn(r, t.flit.f.txn_id);
}

// ======================================================================
// From the HN-F
// ======================================================================

void
RtlHomeProxy::put(MessageBuffer *b, MsgPtr m)
{
    b->enqueue(m, curTick(), clockEdge(Cycles(1)) - curTick(),
               m_ruby_system->getRandomization(),
               m_ruby_system->getWarmupEnabled());
}

RtlHomeProxy::Slot
RtlHomeProxy::slot(int nid, HnfSlotCh ch)
{
    return Slot(new SlotHold{*this, nid, ch});
}

void
RtlHomeProxy::freeSlot(int nid, HnfSlotCh ch)
{
    HnfCrd m{};
    m.nid = nid;
    m.ch = ch;
    m.count = 1;
    channel.sendCrd(m);
}

template <typename M>
std::shared_ptr<M>
RtlHomeProxy::makeMsg(Slot s)
{
    return std::shared_ptr<M>(new M(curTick(), cacheLineSize, m_ruby_system),
                              [s](M *m) mutable {
                                  delete m;
                                  s.reset();
                              });
}

void
RtlHomeProxy::toRsp(Rnf &r, CHIResponseType type, Addr line, int dbid,
                    bool stale, Slot s)
{
    auto m = makeMsg<CHIResponseMsg>(std::move(s));
    m->setaddr(line);
    m->settype(type);
    m->setresponder(m_machineID);
    m->getDestination().add(r.mid);
    m->setdbid(dbid);
    m->setstale(stale);
    if (stale)
        pstats.stale++;
    put(rspOut, m);
}

// A credit for a refused request: gem5's cache may send it again.
void
RtlHomeProxy::grant(Rnf &r, Txn &t, Slot s)
{
    t.refused = false;
    t.granted = true;
    toRsp(r, CHIResponseType_PCrdGrant, t.line, 0, false, std::move(s));
}

void
RtlHomeProxy::recvRsp(const HnfRsp &m)
{
    auto n = rnfOfNid.find(m.f.tgt_id);
    panic_if(n == rnfOfNid.end(), "%s: a response for node %d", name(),
             m.f.tgt_id);
    Rnf &r = rnfs[n->second];
    Slot s = slot(r.nid, HNF_CH_RSP);
    DPRINTF(RtlHome, "rsp RN-F %d txn %d opcode %d resp %d dbid %d\n", r.nid,
            m.f.txn_id, m.f.opcode, m.f.resp, m.f.db_id);

    if (m.f.opcode == RSP_PCrdGrant) {
        // To the oldest request refused with this type, or kept until there
        // is one.
        Txn *best = nullptr;
        for (auto &x : r.txns)
            if (x.second.refused && x.second.pcrdType == m.f.pcrd_type &&
                (!best || x.second.seq < best->seq))
                best = &x.second;
        if (best)
            grant(r, *best, s);
        else
            r.earlyGrants[m.f.pcrd_type]++;
        return;
    }

    Txn &t = findTxn(r, m.f.txn_id, "a response");
    if (m.f.resp_err)
        error("RN-F %d %s of %#llx: RespErr %d", r.nid,
              CHIRequestType_to_string(t.type).c_str(),
              (unsigned long long)t.line, m.f.resp_err);
    const Copy c = r.has(t.line);
    switch (m.f.opcode) {
      case RSP_RetryAck:
        pstats.retries++;
        t.refused = true;
        t.pcrdType = m.f.pcrd_type;
        toRsp(r, CHIResponseType_RetryAck, t.line, 0, false, s);
        if (r.earlyGrants[t.pcrdType] > 0) {
            r.earlyGrants[t.pcrdType]--;
            grant(r, t, nullptr);       // its flit has come and gone
        }
        break;

      case RSP_Comp:
        if (t.type == CHIRequestType_CleanUnique) {
            // Stale: a snoop took the copy while the request was on its way,
            // and the cache will ask for the line.
            const bool stale = c == Copy::I;
            if (!stale)
                r.copy[t.line] = Copy::U;
            t.wantAck = true;
            t.dbid = m.f.db_id;
            t.dataTgt = m.f.src_id;
            toRsp(r, CHIResponseType_Comp_UC, t.line, m.f.db_id, stale, s);
        } else if (t.type == CHIRequestType_Evict) {
            toRsp(r, CHIResponseType_Comp_I, t.line, m.f.db_id,
                  c == Copy::I, s);
            r.copy[t.line] = Copy::I;
            endTxn(r, m.f.txn_id);
        } else {
            panic_if(!isWriteUnique(t.type), "%s: Comp for %s", name(),
                     CHIRequestType_to_string(t.type));
            t.compDone = true;
            toRsp(r, CHIResponseType_Comp, t.line, m.f.db_id, false, s);
            if (t.dataDone)
                endTxn(r, m.f.txn_id);
        }
        break;

      case RSP_CompDBIDResp:
      case RSP_DBIDResp:
        t.haveDbid = true;
        t.dbid = m.f.db_id;
        t.dataTgt = m.f.src_id;
        if (isCopyBack(t.type)) {
            panic_if(m.f.opcode != RSP_CompDBIDResp,
                     "%s: DBIDResp for a CopyBack", name());
            // It was Unique when it was sent; a snoop since has made it stale.
            toRsp(r, CHIResponseType_CompDBIDResp, t.line, m.f.db_id,
                  c != Copy::U, s);
        } else {
            panic_if(!isWriteUnique(t.type), "%s: a DBID for %s", name(),
                     CHIRequestType_to_string(t.type));
            t.compDone = m.f.opcode == RSP_CompDBIDResp;
            toRsp(r, t.compDone ? CHIResponseType_CompDBIDResp
                                : CHIResponseType_DBIDResp,
                  t.line, m.f.db_id, false, s);
        }
        break;

      default:
        panic("%s: response opcode %d", name(), m.f.opcode);
    }
}

void
RtlHomeProxy::recvDat(const HnfDat &m)
{
    auto n = rnfOfNid.find(m.f.tgt_id);
    panic_if(n == rnfOfNid.end(), "%s: data for node %d", name(), m.f.tgt_id);
    Rnf &r = rnfs[n->second];
    panic_if(m.f.opcode != DAT_CompData, "%s: DAT opcode %d", name(),
             m.f.opcode);
    Txn &t = findTxn(r, m.f.txn_id, "CompData");
    panic_if(!isRead(t.type), "%s: CompData for %s", name(),
             CHIRequestType_to_string(t.type));
    if (m.f.resp_err)
        error("RN-F %d %s of %#llx: RespErr %d", r.nid,
              CHIRequestType_to_string(t.type).c_str(),
              (unsigned long long)t.line, m.f.resp_err);

    const int first = m.f.data_id * 16;
    panic_if(m.f.data_len != BEAT || first % BEAT || first >= 64,
             "%s: CompData beat at %d, %d bytes", name(), first,
             m.f.data_len);
    auto p = patches.find(t.line);
    for (int i = first; i < first + BEAT; ++i)
        t.buf[i] = (p != patches.end() && p->second.on[i]) ? p->second.d[i]
                                                           : m.f.data[i];
    t.bytes += BEAT;

    CHIDataType type;
    Copy c = Copy::I;
    switch (m.f.resp) {
      case R_I:     type = CHIDataType_CompData_I; break;
      case R_SC:    type = CHIDataType_CompData_SC; c = Copy::SC; break;
      case R_UC:    type = CHIDataType_CompData_UC; c = Copy::U; break;
      case R_UD_PD: type = CHIDataType_CompData_UD_PD; c = Copy::U; break;
      default:
        panic("%s: CompData with Resp %d", name(), m.f.resp);
    }
    auto msg = makeMsg<CHIDataMsg>(slot(r.nid, HNF_CH_DAT));
    msg->setaddr(t.line);
    msg->settype(type);
    msg->setresponder(m_machineID);
    msg->getDestination().add(r.mid);
    msg->getdataBlk().setData(&t.buf[first], first, BEAT);
    msg->getbitMask().setMask(first, BEAT);
    put(datOut, msg);

    if (t.bytes == BEAT) {
        // The cache acknowledges the first of the two.
        t.wantAck = true;
        t.dbid = m.f.db_id;
        t.dataTgt = m.f.home_n_id;
        r.copy[t.line] = t.type == CHIRequestType_ReadOnce ? r.has(t.line)
                                                           : c;
    }
    if (t.bytes == 64) {
        checkRead(r, t, t.buf);
        if (t.acked) {
            pushRsp(r, RSP_CompAck, t.dbid, t.dataTgt, 0);
            endTxn(r, m.f.txn_id);
        }
    }
}

void
RtlHomeProxy::answerSnoop(Rnf &r, Addr line, const Snoop &s, int resp)
{
    pstats.snoopsAnswered++;
    pushRsp(r, RSP_SnpResp, s.txn, hnfNid, resp);
}

void
RtlHomeProxy::recvSnp(const HnfSnp &m)
{
    auto n = rnfOfNid.find(m.f.tgt_id);
    panic_if(n == rnfOfNid.end(), "%s: a snoop for node %d", name(),
             m.f.tgt_id);
    Rnf &r = rnfs[n->second];
    const Addr line = m.f.addr & ~Addr(63);
    DPRINTF(RtlHome, "snp RN-F %d txn %d opcode %d %#x\n", r.nid, m.f.txn_id,
            m.f.opcode, line);
    pstats.snoops++;
    Slot hold = slot(r.nid, HNF_CH_REQ);
    Snoop s;
    s.txn = m.f.txn_id;
    s.opcode = m.f.opcode;
    const Copy c = r.has(line);
    panic_if(r.snoops.count(line), "%s: RN-F %d snooped twice for %#x",
             name(), r.nid, line);

    CHIRequestType type;
    bool retToSrc = m.f.ret_to_src;
    switch (m.f.opcode) {
      case SNP_SnpShared:
      case SNP_SnpClean:
      case SNP_SnpNotSharedDirty:
        // The caches have allow_SD off, so SnpShared ends Shared Clean, which
        // all three allow.
        if (c == Copy::I) {
            answerSnoop(r, line, s, R_I);
            return;
        }
        if (c == Copy::SC) {
            if (!retToSrc) {
                answerSnoop(r, line, s, R_SC);
                return;
            }
            type = CHIRequestType_SnpOnce;      // the data, the copy kept
            s.asOnce = true;
        } else {
            type = CHIRequestType_SnpShared;
        }
        break;
      case SNP_SnpUnique:
        type = CHIRequestType_SnpUnique;
        break;
      case SNP_SnpCleanInvalid:
      case SNP_SnpMakeInvalid:
        type = CHIRequestType_SnpCleanInvalid;
        retToSrc = false;
        break;
      default:
        panic("%s: snoop opcode %d, which gem5's caches do not know", name(),
              m.f.opcode);
    }
    if (c == Copy::I) {
        answerSnoop(r, line, s, R_I);
        return;
    }
    r.snoops[line] = s;
    auto msg = makeMsg<CHIRequestMsg>(std::move(hold));
    msg->setaddr(line);
    msg->setaccAddr(line);
    msg->setaccSize(cacheLineSize);
    msg->settype(type);
    msg->setrequestor(m_machineID);
    msg->setfwdRequestor(m_machineID);
    msg->setdataToFwdRequestor(false);
    msg->setretToSrc(retToSrc || s.asOnce);
    msg->setallowRetry(false);
    msg->getDestination().add(r.mid);
    put(snpOut, msg);
}

// ======================================================================
// gem5's memory, as the HN-F's SN-F
// ======================================================================

MachineID
RtlHomeProxy::memFor(Addr line) const
{
    return mapAddressToDownstreamMachine(line, MachineType_Memory);
}

void
RtlHomeProxy::recvMemReq(const HnfReq &q)
{
    const bool wr = q.f.opcode == REQ_WriteNoSnpFull;
    panic_if(!snfInGem5, "%s: a memory request, the SN-F is not here", name());
    // Nothing gem5's RN-Fs send makes the HN-F write or read part of a line,
    // and gem5's memory controller takes neither holes nor atomics.
    panic_if(!wr && q.f.opcode != REQ_ReadNoSnp,
             "%s: request %#x to gem5's memory", name(), q.f.opcode);
    panic_if(q.f.size != 6 || q.snp_attr || q.f.exp_comp_ack || q.f.order,
             "%s: memory request %#x: size %d, SnpAttr %d, ExpCompAck %d, "
             "Order %d", name(), q.f.opcode, q.f.size, q.snp_attr,
             q.f.exp_comp_ack, q.f.order);
    MemTxn t;
    t.flit = q;
    t.line = q.f.addr & ~Addr(63);
    t.write = wr;
    memTxns.push_back(t);
    (wr ? pstats.memWrites : pstats.memReads)++;

    auto msg = makeMsg<CHIRequestMsg>(slot(snfNid, HNF_CH_REQ));
    msg->setaddr(t.line);
    msg->setaccAddr(t.line);
    msg->setaccSize(cacheLineSize);
    msg->settype(wr ? CHIRequestType_WriteNoSnp : CHIRequestType_ReadNoSnp);
    msg->setrequestor(m_machineID);
    msg->setfwdRequestor(m_machineID);
    msg->setdataToFwdRequestor(false);
    msg->setallowRetry(q.f.allow_retry);
    msg->settxnId(q.f.txn_id);
    msg->getDestination().add(memFor(t.line));
    put(reqOut, msg);
}

void
RtlHomeProxy::memResponse(const CHIResponseMsg *msg)
{
    const Addr line = msg->getaddr() & ~Addr(63);
    HnfRsp m{};
    m.f.src_id = snfNid;
    m.f.tgt_id = hnfUpNid;
    auto send = [&] { channel.sendMemRsp(m); };

    if (msg->gettype() == CHIResponseType_PCrdGrant) {
        m.f.opcode = RSP_PCrdGrant;
        send();
        return;
    }
    for (auto t = memTxns.begin(); t != memTxns.end(); ++t) {
        if (t->line != line || t->haveDbid)
            continue;
        if (msg->gettype() == CHIResponseType_RetryAck) {
            m.f.opcode = RSP_RetryAck;
            m.f.txn_id = t->flit.f.txn_id;
            send();
            memTxns.erase(t);
            return;
        }
        if (msg->gettype() == CHIResponseType_CompDBIDResp && t->write) {
            t->haveDbid = true;
            auto used = [&](int d) {
                for (auto &x : memTxns)
                    if (x.haveDbid && &x != &*t && x.dbid == d)
                        return true;
                return false;
            };
            while (used(nextDbid))
                nextDbid = (nextDbid + 1) & 0xff;
            t->dbid = nextDbid;
            nextDbid = (nextDbid + 1) & 0xff;
            m.f.opcode = RSP_CompDBIDResp;
            m.f.txn_id = t->flit.f.txn_id;
            m.f.db_id = t->dbid;
            send();
            return;
        }
    }
    panic("%s: %s from memory for %#x", name(),
          CHIResponseType_to_string(msg->gettype()), line);
}

void
RtlHomeProxy::recvMemDat(const HnfDat &d)
{
    for (auto t = memTxns.begin(); t != memTxns.end(); ++t) {
        if (!t->haveDbid || t->dbid != d.f.txn_id)
            continue;
        const int first = d.f.data_id * 16;
        for (int i = first; i < first + BEAT; ++i)
            panic_if(!d.f.be[i], "%s: a hole in a full line to memory",
                     name());
        auto msg = makeMsg<CHIDataMsg>(slot(snfNid, HNF_CH_DAT));
        msg->setaddr(t->line);
        msg->settype(CHIDataType_NCBWrData);
        msg->setresponder(m_machineID);
        msg->getDestination().add(memFor(t->line));
        msg->getdataBlk().setData(&d.f.data[first], first, BEAT);
        msg->getbitMask().setMask(first, BEAT);
        put(datOut, msg);
        t->bytes += BEAT;
        if (t->bytes == 64)
            memTxns.erase(t);
        return;
    }
    panic("%s: write data for DBID %d", name(), d.f.txn_id);
}

void
RtlHomeProxy::memReadData(const CHIDataMsg *msg)
{
    const Addr line = msg->getaddr() & ~Addr(63);
    for (auto t = memTxns.begin(); t != memTxns.end(); ++t) {
        if (t->line != line || t->write)
            continue;
        HnfDat m{};
            m.f.addr = line;
        m.f.opcode = DAT_CompData;
        m.f.src_id = snfNid;
        m.f.tgt_id = t->flit.return_nid;
        m.f.txn_id = t->flit.return_txn_id;
        m.f.home_n_id = t->flit.f.src_id;
        m.f.db_id = t->flit.f.txn_id;
        m.f.resp = R_UC;
        int first = msg->getbitMask().firstBitSet(true);
        panic_if(first % BEAT || msg->getbitMask().count() != BEAT,
                 "%s: %d bytes from memory at %d", name(),
                 msg->getbitMask().count(), first);
        m.f.data_id = first / 16;
        m.f.data_len = BEAT;
        for (int i = first; i < first + BEAT; ++i) {
            m.f.data[i] = msg->getdataBlk().getByte(i);
            m.f.be[i] = 0xff;
        }
        channel.sendMemDat(m);
        t->bytes += BEAT;
        if (t->bytes == 64)
            memTxns.erase(t);
        return;
    }
    panic("%s: data from memory for %#x, not read", name(), line);
}

// ======================================================================
// Functional accesses
// ======================================================================

uint64_t
funcPeek(RubySystem *rs, Addr addr)
{
    auto req = std::make_shared<Request>(addr, 8, 0, Request::funcRequestorId);
    Packet pkt(req, MemCmd::ReadReq);
    uint64_t v = 0;
    pkt.dataStatic(&v);
    panic_if(!rs->functionalRead(&pkt), "no one has %#x", addr);
    return v;
}

uint64_t
RtlHomeProxy::peek(Addr addr)
{
    return funcPeek(m_ruby_system, addr);
}

AccessPermission
RtlHomeProxy::getAccessPermission(const Addr &addr)
{
    const Addr line = addr & ~Addr(63);
    // With no memory controller in gem5 this is the memory.
    if (!snfInGem5)
        return AccessPermission_Backing_Store;
    return seen.count(line) ? AccessPermission_Read_Only
                            : AccessPermission_NotPresent;
}

void
RtlHomeProxy::functionalRead(const Addr &addr, Packet *pkt, WriteMask &mask)
{
    const Addr line = addr & ~Addr(63);
    if (mask.isFull())
        return;
    auto h = home.find(line);
    if (h != home.end()) {
        DataBlock blk(cacheLineSize);
        blk.setData(h->second.data(), 0, 64);
        WriteMask rd(cacheLineSize);
        rd.fillMask();
        // Bytes already found are from an RN-F, and as new or newer.
        for (int i = 0; i < 64; ++i)
            if (mask.test(i))
                rd.setMask(i, 1, false);
        testAndReadMask(line, blk, rd, pkt);
        mask.fillMask();
        pstats.funcReads++;
    } else if (!snfInGem5 && mask.isEmpty()) {
        functionalMemoryRead(pkt);
        mask.fillMask();
    }
}

int
RtlHomeProxy::functionalWrite(const Addr &addr, Packet *pkt)
{
    const Addr line = addr & ~Addr(63);
    int n = 0;
    if (!snfInGem5)
        n += functionalMemoryWrite(pkt);
    if (seen.count(line)) {
        pstats.funcPatches++;
        auto h = home.find(line);
        Patch &p = patches[line];
        for (unsigned i = 0; i < pkt->getSize(); ++i) {
            Addr a = pkt->getAddr() + i;
            if ((a & ~Addr(63)) != line)
                continue;
            uint8_t v = pkt->getConstPtr<uint8_t>()[i];
            p.d[a & 63] = v;
            p.on[a & 63] = true;
            if (h != home.end())
                h->second[a & 63] = v;
        }
        ++n;
    }
    return n;
}

} // namespace ruby
} // namespace gem5
