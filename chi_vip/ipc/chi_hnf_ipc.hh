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

// chi_hnf_ipc.hh — shared memory between gem5 (the RN-Fs) and Questa (the RTL
// HN-F). See doc/hnf_cosim_plan.md.
//
// chi_ipc.hh's records, ring and futex helpers, in a layout of their own: the
// other direction from ChiShmLayout (there the requester is in Questa), so
// nothing that layout pins is touched.
//
// One channel carries every RN-F's traffic, a ring per kind of flit; a record
// names its RN-F by SrcID (to the HN-F) or TgtID (from it). One more set of
// rings is the HN-F's link to an SN-F in gem5, unused when the SN-F is in
// Questa (snf_mode).
//
// Time. Neither side runs ahead of the other by more than one quantum, and
// what one side sends at time t the other sees at t + latency_ps, with
// latency_ps >= quantum_ps. A side enters quantum k (time k * Q) only once
// the other has finished everything before it, so by then every record it can
// see in that quantum has been written: a run does not depend on how the host
// schedules the two processes. quantum_ps = 0 turns this off (records are
// seen at once, no barrier, not repeatable).
//
// Flow control. Towards the HN-F none but the rings' size: the HN-F's L-Credits
// are at its pins, and what they hold back waits in Questa. From the HN-F,
// each RN-F has a few slots per channel (rn_slots), and so has the SN-F: Questa
// takes a flit off a link only into a free one, and gem5 frees it, with a HnfCrd,
// when the RN-F has taken the flit. While none is free the link gets no
// L-Credits, and the HN-F's own queues fill.

#pragma once
#include "chi_ipc.hh"

#include <cerrno>
#include <signal.h>

namespace gem5 { namespace ruby { namespace chi_ipc {

static constexpr uint32_t HNF_MAGIC   = 0x484e4631;   // "HNF1"
static constexpr uint32_t HNF_VERSION = 2;            // of this layout

enum HnfSnfMode : uint32_t { HNF_SNF_GEM5 = 0, HNF_SNF_QUESTA = 1 };

// ── Records: chi_ipc.hh's, with the time they were sent and the CHI fields
// those do not have ─────────────────────────────────────────────────────────
struct HnfReq {
    uint64_t  ps;
    ChiIpcReq f;
    uint8_t   snp_attr, likely_shared, endian, lpid;
    uint16_t  return_nid, return_txn_id;
};
static_assert(sizeof(HnfReq) == 56, "HnfReq layout changed: HNF_VERSION");

struct HnfRsp {
    uint64_t  ps;
    ChiIpcRsp f;
    uint8_t   _pad[4];
};
static_assert(sizeof(HnfRsp) == 32, "HnfRsp layout changed: HNF_VERSION");

// One record per DAT flit, whatever the flit's width: data and be are the
// whole line's, the flit's bytes in their place (from data_id * 16), and
// data_len how many there are.
struct HnfDat {
    uint64_t  ps;
    ChiIpcDat f;
    uint8_t   poison;       // one bit per 8 bytes of the line
    uint8_t   _pad[7];
};
static_assert(sizeof(HnfDat) == 184, "HnfDat layout changed: HNF_VERSION");

struct HnfSnp {             // f.tgt_id names the RN-F snooped
    uint64_t  ps;
    ChiIpcSnp f;
};
static_assert(sizeof(HnfSnp) == 40, "HnfSnp layout changed: HNF_VERSION");

// Slots freed. Channels are numbered as chi::credit_type_e's: SNP, or an SN-F's
// REQ, is REQ there.
enum HnfSlotCh : uint8_t { HNF_CH_REQ = 0, HNF_CH_RSP = 1, HNF_CH_DAT = 2, HNF_NUM_CH = 3 };
struct HnfCrd {
    uint64_t ps;
    uint16_t nid;           // whose: the RN-F's node ID, or the SN-F's
    uint8_t  ch;            // HnfSlotCh
    uint8_t  count;
    uint8_t  _pad[4];
};
static_assert(sizeof(HnfCrd) == 16, "HnfCrd layout changed: HNF_VERSION");

// ── The segment ────────────────────────────────────────────────────────────
struct HnfMemRange {
    uint64_t base, size;    // of the address space
    uint64_t offset;        // in the backing store file
};

struct ChiHnfShmLayout {
    static constexpr int      MAX_RNF    = 64;
    static constexpr int      MAX_RANGES = 8;
    static constexpr uint32_t RING       = 4096;

    // ---- written by gem5 before `ready`, then constant ------------------
    uint32_t magic;
    uint32_t version;
    uint32_t snf_mode;              // HnfSnfMode
    uint32_t num_rnf;
    uint16_t rnf_nid[MAX_RNF];      // RN-F i's node ID, on child link i
    uint16_t hnf_nid;               // the HN-F, child face
    uint16_t hnf_up_nid;            // the HN-F, parent face
    uint16_t snf_nid;
    uint16_t _pad0;
    uint64_t clk_ps;                // the HN-F's clock period
    uint64_t quantum_ps;
    uint64_t latency_ps;            // of the channel, each way

    char        mem_name[64];       // the backing store: a POSIX shm object
    uint32_t    num_ranges;
    uint32_t    _pad1;
    HnfMemRange range[MAX_RANGES];

    // the SN-F in Questa, in HN-F clocks
    uint32_t snf_rd_latency;
    uint32_t snf_wr_latency;
    uint32_t snf_outstanding;
    uint32_t snf_stress;            // 0: fixed and repeatable; else per cent
    uint32_t snf_seed;
    uint32_t _pad2;

    // Slots per RN-F, and of the SN-F in gem5, by HnfSlotCh; 0: no limit
    uint32_t rn_slots[HNF_NUM_CH];
    uint32_t sn_slots[HNF_NUM_CH];

    // ---- state -----------------------------------------------------------
    alignas(64) std::atomic<uint32_t> ready;         // gem5 has filled the above
    std::atomic<uint64_t> questa_ready_ps;           // when the HN-F came up (seen latency_ps later)
    std::atomic<int32_t>  gem5_pid, questa_pid;      // to notice the other dying
    std::atomic<uint32_t> gem5_done;                 // nothing more will be sent
    std::atomic<uint32_t> questa_done;               // Questa has ended, with
    std::atomic<int32_t>  questa_errors;             // this many errors

    // Each side's barrier: everything before *_time_ps is finished.
    alignas(64) std::atomic<uint64_t> gem5_time_ps;
    alignas(64) std::atomic<uint64_t> questa_time_ps;
    alignas(64) std::atomic<uint32_t> gem5_seq;      // futex words: bumped with them
    alignas(64) std::atomic<uint32_t> questa_seq;

    // ---- the RN-F channel --------------------------------------------------
    ChiRingBuf<HnfReq, RING> g2q_req;
    ChiRingBuf<HnfRsp, RING> g2q_rsp;                // CompAck, SnpResp
    ChiRingBuf<HnfDat, RING> g2q_dat;                // write data, SnpRespData
    ChiRingBuf<HnfRsp, RING> q2g_rsp;
    ChiRingBuf<HnfDat, RING> q2g_dat;
    ChiRingBuf<HnfSnp, RING> q2g_snp;
    ChiRingBuf<HnfCrd, RING> g2q_crd;                // slots freed

    // ---- the SN-F link (HNF_SNF_GEM5) ----------------------------------------
    ChiRingBuf<HnfReq, RING> q2g_mreq;
    ChiRingBuf<HnfDat, RING> q2g_mdat;
    ChiRingBuf<HnfRsp, RING> g2q_mrsp;
    ChiRingBuf<HnfDat, RING> g2q_mdat;
    ChiRingBuf<HnfCrd, RING> g2q_mcrd;

    // Where an address is in the backing store; false if in no range.
    bool mem_offset(uint64_t addr, uint64_t &off) const {
        for (uint32_t i = 0; i < num_ranges; ++i)
            if (addr >= range[i].base && addr - range[i].base < range[i].size) {
                off = range[i].offset + (addr - range[i].base);
                return true;
            }
        return false;
    }
};

// The oldest record, if its time has come: FIFO, so one still on its way
// holds those behind it. Without a quantum the two sides' times have nothing
// to do with each other, and a record is there as soon as it is written.
template<typename T, uint32_t N>
inline bool hnf_pop(ChiRingBuf<T, N> &r, uint64_t now, const ChiHnfShmLayout &s, T &v)
{
    uint32_t t = r.tail.load(std::memory_order_relaxed);
    if (t == r.head.load(std::memory_order_acquire)) return false;
    if (s.quantum_ps && r.entries[t & r.MASK].ps + s.latency_ps > now) return false;
    return r.pop(v);
}

// ── The barrier ────────────────────────────────────────────────────────────
// Finished with everything before `time`: tell the other side, and wait until
// it is too. Both sides call it at each multiple of the quantum.
// Returns 0, or 1 if the other side is done (it will not be waited for
// again), or -1 if it died.
inline int hnf_barrier(std::atomic<uint64_t> &mine, std::atomic<uint32_t> &my_seq,
                       std::atomic<uint64_t> &theirs, std::atomic<uint32_t> &their_seq,
                       std::atomic<uint32_t> &their_done, std::atomic<int32_t> &their_pid,
                       uint64_t time)
{
    mine.store(time, std::memory_order_release);
    my_seq.fetch_add(1, std::memory_order_release);
    futex_wake(&my_seq);
    for (;;) {
        // The seq before the check: a change in between ends the wait at once.
        uint32_t s = their_seq.load(std::memory_order_acquire);
        if (their_done.load(std::memory_order_acquire)) return 1;
        if (theirs.load(std::memory_order_acquire) >= time) return 0;
        futex_wait(&their_seq, s);
        int32_t pid = their_pid.load(std::memory_order_relaxed);
        if (pid > 0 && kill(pid, 0) != 0 && errno == ESRCH
            && !their_done.load(std::memory_order_acquire)) return -1;
    }
}

}}} // namespace gem5::ruby::chi_ipc
