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

// CHI flits as TLM2 payloads, with the SCC (Minres) CHI extensions: what
// travels on the sockets of RnfTlmChannel and ChiShmHome.
//
// One payload is one flit, blocking transport, no phases; the flit is in an
// extension, its data in the generic payload:
//
//   REQ   chi_ctrl_extension: cmn, req     address
//   RSP   chi_ctrl_extension: cmn, resp
//   SNP   chi_snp_extension: cmn, req      address; resp.tgt_id the RN-F
//                                          snooped, which a SNP flit does
//                                          not name and one channel needs
//   DAT   chi_data_extension: cmn, dat     data and byte enables of the flit
//                                          (from DataID * 16 in the line);
//                                          the address is not used
//   CRD   chi_credit_extension, chi_ctrl_extension: cmn.src_id the node
//                                          slots freed: type REQ for SNP (or an
//                                          SN-F's REQ), RESP, DATA
//
// The flits are chi_hnf_ipc.hh's records.

#ifndef __CHI_VIP_CHI_TLM_FLITS_HH__
#define __CHI_VIP_CHI_TLM_FLITS_HH__

#include <typeindex>

#include "systemc/ext/systemc"

// The SCC headers are written for an Accellera SystemC, which has this name;
// gem5's has the type itself.
namespace sc_core
{
using sc_type_index = std::type_index;
}

#include <tlm>
#include <chi/chi_tlm.h>

#include "chi_hnf_ipc.hh"

namespace gem5
{
namespace chi_tlm
{

using namespace ruby::chi_ipc;
using Payload = tlm::tlm_generic_payload;

// A payload and its extension, on the stack: the extension is taken off before
// the payload would delete it.
template <typename Ext>
struct Carrier
{
    Payload gp;
    Ext ext;

    Carrier()
    {
        gp.set_command(tlm::TLM_IGNORE_COMMAND);
        gp.set_data_ptr(nullptr);
        gp.set_data_length(0);
        gp.set_streaming_width(0);
        gp.set_byte_enable_ptr(nullptr);
        gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
        gp.set_extension(&ext);
    }
    ~Carrier() { gp.template clear_extension<Ext>(); }
};

struct ReqCarrier : Carrier<chi::chi_ctrl_extension>
{
    explicit ReqCarrier(const HnfReq &m)
    {
        gp.set_address(m.f.addr);
        ext.cmn.set_txn_id(m.f.txn_id);
        ext.cmn.set_src_id(m.f.src_id);
        ext.cmn.set_qos(m.f.qos);
        auto &r = ext.req;
        r.set_opcode(static_cast<chi::req_optype_e>(m.f.opcode));
        r.set_tgt_id(m.f.tgt_id);
        r.set_non_secure(m.f.ns);
        r.set_allow_retry(m.f.allow_retry);
        r.set_order(m.f.order);
        r.set_mem_attr(m.f.mem_attr);
        r.set_size(m.f.size);
        r.set_snoop_me(m.f.snoop_me);
        r.set_excl(m.f.exc_l);
        r.set_pcrd_type(m.f.pcrd_type);
        r.set_exp_comp_ack(m.f.exp_comp_ack);
        r.set_snp_attr(m.snp_attr);
        r.set_likely_shared(m.likely_shared);
        r.set_endian(m.endian);
        r.set_lp_id(m.lpid);
        r.set_return_n_id(m.return_nid);
        r.set_return_txn_id(m.return_txn_id);
    }
};

inline bool
toReq(const Payload &gp, uint64_t ps, HnfReq &m)
{
    auto *e = gp.get_extension<chi::chi_ctrl_extension>();
    if (!e)
        return false;
    const auto &r = e->req;
    m = HnfReq{};
    m.ps = ps;
    m.f.addr = gp.get_address();
    m.f.opcode = static_cast<uint8_t>(r.get_opcode());
    m.f.txn_id = e->cmn.get_txn_id();
    m.f.src_id = e->cmn.get_src_id();
    m.f.qos = e->cmn.get_qos();
    m.f.tgt_id = r.get_tgt_id();
    m.f.ns = r.is_non_secure();
    m.f.allow_retry = r.is_allow_retry();
    m.f.order = r.get_order();
    m.f.mem_attr = r.get_mem_attr();
    m.f.size = r.get_size();
    m.f.snoop_me = r.is_snoop_me();
    m.f.exc_l = r.is_excl();
    m.f.pcrd_type = r.get_pcrd_type();
    m.f.exp_comp_ack = r.is_exp_comp_ack();
    m.snp_attr = r.is_snp_attr();
    m.likely_shared = r.is_likely_shared();
    m.endian = r.is_endian();
    m.lpid = r.get_lp_id();
    m.return_nid = r.get_return_n_id();
    m.return_txn_id = r.get_return_txn_id();
    return true;
}

struct RspCarrier : Carrier<chi::chi_ctrl_extension>
{
    explicit RspCarrier(const HnfRsp &m)
    {
        ext.cmn.set_txn_id(m.f.txn_id);
        ext.cmn.set_src_id(m.f.src_id);
        ext.cmn.set_qos(m.f.qos);
        auto &r = ext.resp;
        r.set_opcode(static_cast<chi::rsp_optype_e>(m.f.opcode));
        r.set_tgt_id(m.f.tgt_id);
        r.set_resp(static_cast<chi::rsp_resptype_e>(m.f.resp));
        r.set_resp_err(static_cast<chi::rsp_resperrtype_e>(m.f.resp_err));
        r.set_pcrd_type(m.f.pcrd_type);
        r.set_db_id(m.f.db_id);
        r.set_fwd_state(m.f.fwd_state);
        r.set_data_pull(m.f.data_pull);
    }
};

inline bool
toRsp(const Payload &gp, uint64_t ps, HnfRsp &m)
{
    auto *e = gp.get_extension<chi::chi_ctrl_extension>();
    if (!e)
        return false;
    const auto &r = e->resp;
    m = HnfRsp{};
    m.ps = ps;
    m.f.opcode = static_cast<uint8_t>(r.get_opcode());
    m.f.txn_id = e->cmn.get_txn_id();
    m.f.src_id = e->cmn.get_src_id();
    m.f.qos = e->cmn.get_qos();
    m.f.tgt_id = r.get_tgt_id();
    m.f.resp = static_cast<uint8_t>(r.get_resp());
    m.f.resp_err = static_cast<uint8_t>(r.get_resp_err());
    m.f.pcrd_type = r.get_pcrd_type();
    m.f.db_id = r.get_db_id();
    m.f.fwd_state = r.get_fwd_state();
    m.f.data_pull = r.get_data_pull();
    return true;
}

struct SnpCarrier : Carrier<chi::chi_snp_extension>
{
    explicit SnpCarrier(const HnfSnp &m)
    {
        gp.set_address(m.f.addr);
        ext.cmn.set_txn_id(m.f.txn_id);
        ext.cmn.set_src_id(m.f.src_id);
        ext.cmn.set_qos(m.f.qos);
        auto &r = ext.req;
        r.set_opcode(static_cast<chi::snp_optype_e>(m.f.opcode));
        r.set_fwd_n_id(m.f.fwd_n_id);
        r.set_fwd_txn_id(m.f.fwd_txn_id);
        r.set_non_secure(m.f.ns);
        r.set_ret_to_src(m.f.ret_to_src);
        r.set_do_not_goto_sd(m.f.do_not_goto_sd);
        r.set_do_not_data_pull(m.f.do_not_data_pull);
        ext.resp.set_tgt_id(m.f.tgt_id);
    }
};

inline bool
toSnp(const Payload &gp, uint64_t ps, HnfSnp &m)
{
    auto *e = gp.get_extension<chi::chi_snp_extension>();
    if (!e)
        return false;
    const auto &r = e->req;
    m = HnfSnp{};
    m.ps = ps;
    m.f.addr = gp.get_address();
    m.f.opcode = static_cast<uint8_t>(r.get_opcode());
    m.f.txn_id = e->cmn.get_txn_id();
    m.f.src_id = e->cmn.get_src_id();
    m.f.qos = e->cmn.get_qos();
    m.f.fwd_n_id = r.get_fwd_n_id();
    m.f.fwd_txn_id = r.get_fwd_txn_id();
    m.f.ns = r.is_non_secure();
    m.f.ret_to_src = r.is_ret_to_src();
    m.f.do_not_goto_sd = r.is_do_not_goto_sd();
    m.f.do_not_data_pull = r.is_do_not_data_pull();
    m.f.tgt_id = e->resp.get_tgt_id();
    return true;
}

struct DatCarrier : Carrier<chi::chi_data_extension>
{
    HnfDat copy;        // the payload's data and byte enables point into it

    explicit DatCarrier(const HnfDat &m) : copy(m)
    {
        const int first = m.f.data_id * 16;
        gp.set_command(tlm::TLM_WRITE_COMMAND);
        gp.set_address(0);
        gp.set_data_ptr(&copy.f.data[first]);
        gp.set_data_length(m.f.data_len);
        gp.set_streaming_width(m.f.data_len);
        gp.set_byte_enable_ptr(&copy.f.be[first]);
        gp.set_byte_enable_length(m.f.data_len);
        ext.cmn.set_txn_id(m.f.txn_id);
        ext.cmn.set_src_id(m.f.src_id);
        ext.cmn.set_qos(m.f.qos);
        auto &d = ext.dat;
        d.set_opcode(static_cast<chi::dat_optype_e>(m.f.opcode));
        d.set_tgt_id(m.f.tgt_id);
        d.set_home_n_id(m.f.home_n_id);
        d.set_db_id(m.f.db_id);
        d.set_resp(static_cast<chi::dat_resptype_e>(m.f.resp));
        d.set_resp_err(static_cast<chi::rsp_resperrtype_e>(m.f.resp_err));
        d.set_data_id(m.f.data_id);
        d.set_cc_id(m.f.cc_id);
        d.set_poison(m.poison >> (m.f.data_id * 2));
    }
};

inline bool
toDat(const Payload &gp, uint64_t ps, HnfDat &m)
{
    auto *e = gp.get_extension<chi::chi_data_extension>();
    if (!e)
        return false;
    const auto &d = e->dat;
    m = HnfDat{};
    m.ps = ps;
    m.f.opcode = static_cast<uint8_t>(d.get_opcode());
    m.f.txn_id = e->cmn.get_txn_id();
    m.f.src_id = e->cmn.get_src_id();
    m.f.qos = e->cmn.get_qos();
    m.f.tgt_id = d.get_tgt_id();
    m.f.home_n_id = d.get_home_n_id();
    m.f.db_id = d.get_db_id();
    m.f.resp = static_cast<uint8_t>(d.get_resp());
    m.f.resp_err = static_cast<uint8_t>(d.get_resp_err());
    m.f.data_id = d.get_data_id();
    m.f.cc_id = d.get_cc_id();
    m.f.data_len = gp.get_data_length();
    const unsigned first = m.f.data_id * 16u;
    if (!gp.get_data_ptr() || first + m.f.data_len > 64)
        return false;
    memcpy(&m.f.data[first], gp.get_data_ptr(), m.f.data_len);
    const uint8_t *be = gp.get_byte_enable_ptr();
    for (unsigned i = 0; i < m.f.data_len; ++i)
        m.f.be[first + i] =
            !be || be[i % gp.get_byte_enable_length()] ? 0xff : 0;
    m.poison = d.get_poison() << (m.f.data_id * 2);
    return true;
}

struct CrdCarrier : Carrier<chi::chi_credit_extension>
{
    chi::chi_ctrl_extension node;

    explicit CrdCarrier(const HnfCrd &m)
    {
        static const chi::credit_type_e types[] = {
            chi::credit_type_e::REQ, chi::credit_type_e::RESP,
            chi::credit_type_e::DATA};
        ext.type = types[m.ch];
        ext.count = m.count;
        node.cmn.set_src_id(m.nid);
        gp.set_extension(&node);
    }
    ~CrdCarrier() { gp.clear_extension<chi::chi_ctrl_extension>(); }
};

inline bool
toCrd(const Payload &gp, uint64_t ps, HnfCrd &m)
{
    auto *e = gp.get_extension<chi::chi_credit_extension>();
    auto *n = gp.get_extension<chi::chi_ctrl_extension>();
    if (!e || !n)
        return false;
    m = HnfCrd{};
    m.ps = ps;
    m.nid = n->cmn.get_src_id();
    m.count = e->count;
    switch (e->type) {
      case chi::credit_type_e::REQ:  m.ch = HNF_CH_REQ; break;
      case chi::credit_type_e::RESP: m.ch = HNF_CH_RSP; break;
      case chi::credit_type_e::DATA: m.ch = HNF_CH_DAT; break;
      default: return false;
    }
    return true;
}

} // namespace chi_tlm
} // namespace gem5

#endif // __CHI_VIP_CHI_TLM_FLITS_HH__
