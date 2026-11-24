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

#include "ChiShmHome.hh"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include "base/logging.hh"
#include "mem/physical.hh"
#include "sim/core.hh"
#include "sim/system.hh"

namespace gem5
{

using namespace chi_tlm;

ChiShmHome::ChiShmHome(const ChiShmHomeParams &p,
                       const sc_core::sc_module_name &name)
    : sc_core::sc_module(name), params(p), quantum(p.quantum_ps),
      latency(p.latency_ps),
      req("req"), crsp("crsp"), cdat("cdat"), crd("crd"), mrsp("mrsp"),
      mrdat("mrdat"), rsp("rsp"), dat("dat"), snp("snp"), mreq("mreq"), mwdat("mwdat"),
      reqPort(req, p.name + ".req", InvalidPortID),
      crspPort(crsp, p.name + ".crsp", InvalidPortID),
      cdatPort(cdat, p.name + ".cdat", InvalidPortID),
      crdPort(crd, p.name + ".crd", InvalidPortID),
      mrspPort(mrsp, p.name + ".mrsp", InvalidPortID),
      mrdatPort(mrdat, p.name + ".mrdat", InvalidPortID),
      rspPort(rsp, p.name + ".rsp", InvalidPortID),
      datPort(dat, p.name + ".dat", InvalidPortID),
      snpPort(snp, p.name + ".snp", InvalidPortID),
      mreqPort(mreq, p.name + ".mreq", InvalidPortID),
      mwdatPort(mwdat, p.name + ".mwdat", InvalidPortID)
{
    fatal_if(p.rnf_nids.size() > ChiHnfShmLayout::MAX_RNF,
             "%s: too many RN-Fs", p.name);
    fatal_if(quantum && latency < quantum,
             "%s: the channel latency must be at least the quantum", p.name);
    fatal_if(sim_clock::Frequency != 1000000000000ULL,
             "%s: a tick must be a picosecond", p.name);
    fatal_if(p.rn_slots.size() != HNF_NUM_CH || p.sn_slots.size() != HNF_NUM_CH,
             "%s: slots are for three channels", p.name);

    req.register_b_transport(this, &ChiShmHome::reqIn);
    crsp.register_b_transport(this, &ChiShmHome::crspIn);
    cdat.register_b_transport(this, &ChiShmHome::cdatIn);
    crd.register_b_transport(this, &ChiShmHome::crdIn);
    mrsp.register_b_transport(this, &ChiShmHome::mrspIn);
    mrdat.register_b_transport(this, &ChiShmHome::mrdatIn);

    SC_METHOD(barrier);
    sensitive << barrierEvent;
    dont_initialize();
    SC_METHOD(deliver);
    sensitive << deliverEvent;
    dont_initialize();
}

ChiShmHome::~ChiShmHome()
{
    if (shm)
        munmap(shm, sizeof(ChiHnfShmLayout));
}

Port &
ChiShmHome::gem5_getPort(const std::string &if_name, int idx)
{
    if (if_name == "req")   return reqPort;
    if (if_name == "crsp")  return crspPort;
    if (if_name == "cdat")  return cdatPort;
    if (if_name == "crd")   return crdPort;
    if (if_name == "mrsp")  return mrspPort;
    if (if_name == "mrdat") return mrdatPort;
    if (if_name == "rsp")   return rspPort;
    if (if_name == "dat")   return datPort;
    if (if_name == "snp")   return snpPort;
    if (if_name == "mreq")  return mreqPort;
    if (if_name == "mwdat") return mwdatPort;
    return sc_core::sc_module::gem5_getPort(if_name, idx);
}

uint64_t
ChiShmHome::now() const
{
    return sc_core::sc_time_stamp().value();
}

// Make the segment, and tell the simulator how this run is set up.
void
ChiShmHome::end_of_elaboration()
{
    const auto &p = params;
    fatal_if(sc_core::sc_get_time_resolution() !=
             sc_core::sc_time(1, sc_core::SC_PS),
             "%s: SystemC's time resolution must be a picosecond", name());

    shm_unlink(p.shm_name.c_str());
    int fd = shm_open(p.shm_name.c_str(), O_CREAT | O_RDWR, 0600);
    fatal_if(fd < 0 || ftruncate(fd, sizeof(ChiHnfShmLayout)) != 0,
             "%s: shm '%s': %s", name(), p.shm_name, strerror(errno));
    void *m = mmap(nullptr, sizeof(ChiHnfShmLayout), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    fatal_if(m == MAP_FAILED, "%s: mmap: %s", name(), strerror(errno));
    close(fd);
    shm = new (m) ChiHnfShmLayout();

    shm->magic = HNF_MAGIC;
    shm->version = HNF_VERSION;
    shm->snf_mode = p.snf_in_gem5 ? HNF_SNF_GEM5 : HNF_SNF_QUESTA;
    shm->num_rnf = p.rnf_nids.size();
    for (size_t i = 0; i < p.rnf_nids.size(); ++i)
        shm->rnf_nid[i] = p.rnf_nids[i];
    shm->hnf_nid = p.hnf_nid;
    shm->hnf_up_nid = p.hnf_up_nid;
    shm->snf_nid = p.snf_nid;
    shm->clk_ps = p.clk_ps;
    shm->quantum_ps = quantum;
    shm->latency_ps = latency;
    shm->snf_rd_latency = p.snf_rd_latency;
    shm->snf_wr_latency = p.snf_wr_latency;
    shm->snf_outstanding = p.snf_outstanding;
    shm->snf_stress = p.snf_stress;
    shm->snf_seed = p.snf_seed;
    for (int c = 0; c < HNF_NUM_CH; ++c) {
        shm->rn_slots[c] = p.rn_slots[c];
        shm->sn_slots[c] = p.sn_slots[c];
    }

    // The backing store's ranges, if it is a file.
    const std::string &store = p.system->params().shared_backstore;
    if (!store.empty()) {
        fatal_if(store.size() >= sizeof(shm->mem_name), "%s: name of '%s'",
                 name(), store);
        strncpy(shm->mem_name, store.c_str(), sizeof(shm->mem_name) - 1);
        for (const auto &e : p.system->getPhysMem().getBackingStore()) {
            if (!e.inAddrMap)
                continue;
            fatal_if(shm->num_ranges == ChiHnfShmLayout::MAX_RANGES,
                     "%s: too many memory ranges", name());
            shm->range[shm->num_ranges++] = {
                e.range.start(), e.range.size(), (uint64_t)e.shmOffset};
        }
    }
    fatal_if(!p.snf_in_gem5 && shm->num_ranges == 0,
             "%s: the SN-F in the simulator needs System.shared_backstore",
             name());

    shm->gem5_pid.store(getpid());
    shm->ready.store(1, std::memory_order_release);
    registerExitCallback([this] { finish(); });
}

void
ChiShmHome::start_of_simulation()
{
    barrierEvent.notify(sc_core::sc_time(quantum ? quantum : params.clk_ps,
                                         sc_core::SC_PS));
}

// ---- time ---------------------------------------------------------------

void
ChiShmHome::barrier()
{
    if (quantum) {
        int s = hnf_barrier(shm->gem5_time_ps, shm->gem5_seq,
                            shm->questa_time_ps, shm->questa_seq,
                            shm->questa_done, shm->questa_pid, now());
        fatal_if(s != 0, "%s: the HN-F's simulator %s", name(),
                 s < 0 ? "died" : "ended");
    } else {
        fatal_if(shm->questa_done.load(), "%s: the HN-F's simulator ended",
                 name());
    }
    barrierEvent.notify(sc_core::sc_time(quantum ? quantum : params.clk_ps,
                                         sc_core::SC_PS));

    // Everything in the rings, each to wait here for its time.
    HnfRsp r;
    while (shm->q2g_rsp.pop(r)) qRsp.push_back(r);
    HnfDat d;
    while (shm->q2g_dat.pop(d)) qDat.push_back(d);
    while (shm->q2g_mdat.pop(d)) qMwdat.push_back(d);
    HnfSnp s;
    while (shm->q2g_snp.pop(s)) qSnp.push_back(s);
    HnfReq q;
    while (shm->q2g_mreq.pop(q)) qMreq.push_back(q);
    scheduleDelivery();
}

void
ChiShmHome::scheduleDelivery()
{
    uint64_t t = ~0ULL;
    if (!qRsp.empty()) t = std::min(t, due(qRsp.front().ps));
    if (!qDat.empty()) t = std::min(t, due(qDat.front().ps));
    if (!qSnp.empty()) t = std::min(t, due(qSnp.front().ps));
    if (!qMreq.empty()) t = std::min(t, due(qMreq.front().ps));
    if (!qMwdat.empty()) t = std::min(t, due(qMwdat.front().ps));
    if (t == ~0ULL)
        return;
    // The earlier of this and what is already set, as sc_event keeps it.
    deliverEvent.notify(sc_core::sc_time(t > now() ? t - now() : 0,
                                         sc_core::SC_PS));
}

void
ChiShmHome::deliver()
{
    const uint64_t n = now();
    while (!qRsp.empty() && due(qRsp.front().ps) <= n) {
        RspCarrier c(qRsp.front());
        take(qRsp.front().f.tgt_id, HNF_CH_RSP);
        qRsp.pop_front();
        send(rsp, c.gp);
    }
    while (!qDat.empty() && due(qDat.front().ps) <= n) {
        DatCarrier c(qDat.front());
        take(qDat.front().f.tgt_id, HNF_CH_DAT);
        qDat.pop_front();
        send(dat, c.gp);
    }
    while (!qSnp.empty() && due(qSnp.front().ps) <= n) {
        SnpCarrier c(qSnp.front());
        take(qSnp.front().f.tgt_id, HNF_CH_REQ);
        qSnp.pop_front();
        send(snp, c.gp);
    }
    while (!qMreq.empty() && due(qMreq.front().ps) <= n) {
        ReqCarrier c(qMreq.front());
        take(params.snf_nid, HNF_CH_REQ);
        qMreq.pop_front();
        send(mreq, c.gp);
    }
    while (!qMwdat.empty() && due(qMwdat.front().ps) <= n) {
        DatCarrier c(qMwdat.front());
        take(params.snf_nid, HNF_CH_DAT);
        qMwdat.pop_front();
        send(mwdat, c.gp);
    }
    scheduleDelivery();
}

// A flit of the HN-F's for a node: there must have been a slot for it.
void
ChiShmHome::take(int nid, HnfSlotCh ch)
{
    const auto &slots = nid == params.snf_nid ? params.sn_slots
                                              : params.rn_slots;
    const uint32_t n = ++taken[nid][ch];
    panic_if(slots[ch] && n > slots[ch],
             "%s: %d flits on channel %d for node %d, which has %d slots",
             name(), n, ch, nid, slots[ch]);
}

void
ChiShmHome::send(Initiator &s, Payload &gp)
{
    sc_core::sc_time t = sc_core::SC_ZERO_TIME;
    s->b_transport(gp, t);
    panic_if(gp.get_response_status() != tlm::TLM_OK_RESPONSE,
             "%s: gem5 refused a flit on %s", name(), s.name());
}

// ---- flits for the HN-F ----------------------------------------------------

#define CHI_TLM_IN(fn, Flit, conv, ring)                                      \
    void                                                                      \
    ChiShmHome::fn(Payload &gp, sc_core::sc_time &t)                          \
    {                                                                         \
        Flit m;                                                               \
        const uint64_t ps = now() + t.value();                                \
        if (!conv(gp, ps, m)) {                                               \
            gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);          \
            return;                                                           \
        }                                                                     \
        panic_if(!shm->ring.push(m), "%s: " #ring " full", name());           \
        gp.set_response_status(tlm::TLM_OK_RESPONSE);                         \
    }

CHI_TLM_IN(reqIn, HnfReq, toReq, g2q_req)
CHI_TLM_IN(crspIn, HnfRsp, toRsp, g2q_rsp)
CHI_TLM_IN(cdatIn, HnfDat, toDat, g2q_dat)
CHI_TLM_IN(mrspIn, HnfRsp, toRsp, g2q_mrsp)
CHI_TLM_IN(mrdatIn, HnfDat, toDat, g2q_mdat)

// Slots freed.
void
ChiShmHome::crdIn(Payload &gp, sc_core::sc_time &t)
{
    HnfCrd m;
    if (!toCrd(gp, now() + t.value(), m) || taken[m.nid][m.ch] < m.count) {
        gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        return;
    }
    taken[m.nid][m.ch] -= m.count;
    const bool sn = m.nid == params.snf_nid;
    // Nothing is waiting for it once the simulator has been told to end.
    panic_if(!finished && !(sn ? shm->g2q_mcrd : shm->g2q_crd).push(m),
             "%s: g2q_crd full", name());
    gp.set_response_status(tlm::TLM_OK_RESPONSE);
}

// ---- the end -----------------------------------------------------------------

int
ChiShmHome::finish()
{
    if (finished || !shm)
        return result;
    finished = true;
    shm->gem5_done.store(1, std::memory_order_release);
    shm->gem5_seq.fetch_add(1, std::memory_order_release);
    futex_wake(&shm->gem5_seq);
    int pid = shm->questa_pid.load();
    if (pid > 0) {
        for (int i = 0; i < 6000 && !shm->questa_done.load(); ++i) {
            if (kill(pid, 0) != 0 && errno == ESRCH)
                break;
            usleep(10000);
        }
        if (!shm->questa_done.load()) {
            warn("%s: the HN-F's simulator did not end", name());
            result = -1;
        } else {
            result = shm->questa_errors.load();
        }
    }
    shm_unlink(params.shm_name.c_str());
    return result;
}

ChiShmHome *
ChiShmHomeParams::create() const
{
    return new ChiShmHome(*this, sc_core::sc_module_name(name.c_str()));
}

} // namespace gem5
