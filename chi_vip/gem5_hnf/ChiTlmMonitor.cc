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

#include "ChiTlmMonitor.hh"

#include "base/cprintf.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/RtlHome.hh"

namespace gem5
{

using namespace chi_tlm;

ChiTlmMonitor::Link::Link(ChiTlmMonitor &m, const std::string &base,
                          const std::string &what_, bool to_home)
    : mon(m), what(what_), toHome(to_home), in((what_ + "_in").c_str()),
      out((what_ + "_out").c_str()),
      inPort(in, base + "." + what_ + "_in", InvalidPortID),
      outPort(out, base + "." + what_ + "_out", InvalidPortID)
{
    in.register_b_transport(this, &Link::b_transport);
}

void
ChiTlmMonitor::Link::b_transport(Payload &gp, sc_core::sc_time &t)
{
    mon.look(*this, gp);
    out->b_transport(gp, t);
}

ChiTlmMonitor::ChiTlmMonitor(const ChiTlmMonitorParams &p,
                             const sc_core::sc_module_name &name)
    : sc_core::sc_module(name)
{
    for (const char *w : {"req", "crsp", "cdat", "crd", "mrsp", "mrdat"})
        links[w] = std::make_unique<Link>(*this, p.name, w, true);
    for (const char *w : {"rsp", "dat", "snp", "mreq", "mwdat"})
        links[w] = std::make_unique<Link>(*this, p.name, w, false);
}

// "req_in" faces the sender, "req_out" the receiver.
Port &
ChiTlmMonitor::gem5_getPort(const std::string &if_name, int idx)
{
    auto u = if_name.rfind('_');
    if (u != std::string::npos) {
        auto l = links.find(if_name.substr(0, u));
        if (l != links.end()) {
            if (if_name.substr(u) == "_in")  return l->second->inPort;
            if (if_name.substr(u) == "_out") return l->second->outPort;
        }
    }
    return sc_core::sc_module::gem5_getPort(if_name, idx);
}

void
ChiTlmMonitor::look(const Link &l, const Payload &gp)
{
    int src = -1, tgt = -1, txn = -1, op = -1;
    if (l.what == "req" || l.what == "mreq") {
        HnfReq m;
        panic_if(!toReq(gp, 0, m), "%s: not a REQ", name());
        src = m.f.src_id; tgt = m.f.tgt_id; txn = m.f.txn_id; op = m.f.opcode;
    } else if (l.what == "snp") {
        HnfSnp m;
        panic_if(!toSnp(gp, 0, m), "%s: not a SNP", name());
        src = m.f.src_id; tgt = m.f.tgt_id; txn = m.f.txn_id; op = m.f.opcode;
    } else if (l.what == "crd") {
        HnfCrd m;
        panic_if(!toCrd(gp, 0, m), "%s: not a CRD", name());
        counts[m.nid]["crd"] += m.count;
        return;
    } else if (l.what == "rsp" || l.what == "crsp" || l.what == "mrsp") {
        HnfRsp m;
        panic_if(!toRsp(gp, 0, m), "%s: not a RSP", name());
        src = m.f.src_id; tgt = m.f.tgt_id; txn = m.f.txn_id; op = m.f.opcode;
    } else {
        HnfDat m;
        panic_if(!toDat(gp, 0, m), "%s: not a DAT", name());
        src = m.f.src_id; tgt = m.f.tgt_id; txn = m.f.txn_id; op = m.f.opcode;
    }
    counts[l.toHome ? src : tgt][l.what]++;
    DPRINTFS(RtlHome, (&l), "%s src %d tgt %d txn %d opcode %#x %#x\n",
             l.what, src, tgt, txn, op, gp.get_address());
}

std::string
ChiTlmMonitor::report() const
{
    std::string s;
    for (const auto &n : counts) {
        s += csprintf("node %d:", n.first);
        for (const auto &c : n.second)
            s += csprintf(" %s %d", c.first, c.second);
        s += "\n";
    }
    return s;
}

ChiTlmMonitor *
ChiTlmMonitorParams::create() const
{
    return new ChiTlmMonitor(*this, sc_core::sc_module_name(name.c_str()));
}

} // namespace gem5
