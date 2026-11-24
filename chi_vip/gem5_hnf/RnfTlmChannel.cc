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

#include "RnfTlmChannel.hh"

#include "base/logging.hh"

namespace gem5
{

using namespace chi_tlm;

RnfTlmChannel::RnfTlmChannel(const RnfTlmChannelParams &p,
                             const sc_core::sc_module_name &name)
    : sc_core::sc_module(name),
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
    rsp.register_b_transport(this, &RnfTlmChannel::rspIn);
    dat.register_b_transport(this, &RnfTlmChannel::datIn);
    snp.register_b_transport(this, &RnfTlmChannel::snpIn);
    mreq.register_b_transport(this, &RnfTlmChannel::mreqIn);
    mwdat.register_b_transport(this, &RnfTlmChannel::mwdatIn);
}

Port &
RnfTlmChannel::gem5_getPort(const std::string &if_name, int idx)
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

void
RnfTlmChannel::send(Initiator &s, Payload &gp)
{
    sc_core::sc_time t = sc_core::SC_ZERO_TIME;
    s->b_transport(gp, t);
    panic_if(gp.get_response_status() != tlm::TLM_OK_RESPONSE,
             "%s: the home refused a flit on %s", name(), s.name());
    panic_if(t != sc_core::SC_ZERO_TIME, "%s: %s took time", name(),
             s.name());
}

void RnfTlmChannel::sendReq(const HnfReq &m) { ReqCarrier c(m); send(req, c.gp); }
void RnfTlmChannel::sendRsp(const HnfRsp &m) { RspCarrier c(m); send(crsp, c.gp); }
void RnfTlmChannel::sendDat(const HnfDat &m) { DatCarrier c(m); send(cdat, c.gp); }
void RnfTlmChannel::sendCrd(const HnfCrd &m) { CrdCarrier c(m); send(crd, c.gp); }
void RnfTlmChannel::sendMemRsp(const HnfRsp &m) { RspCarrier c(m); send(mrsp, c.gp); }
void RnfTlmChannel::sendMemDat(const HnfDat &m) { DatCarrier c(m); send(mrdat, c.gp); }

// The user acts on a flit as it comes.
#define CHI_TLM_IN(fn, Flit, conv, recv)                                      \
    void                                                                      \
    RnfTlmChannel::fn(Payload &gp, sc_core::sc_time &t)                       \
    {                                                                         \
        Flit m;                                                               \
        if (!user || !conv(gp, 0, m)) {                                       \
            gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);          \
            return;                                                           \
        }                                                                     \
        user->recv(m);                                                        \
        gp.set_response_status(tlm::TLM_OK_RESPONSE);                         \
    }

CHI_TLM_IN(rspIn, HnfRsp, toRsp, recvRsp)
CHI_TLM_IN(datIn, HnfDat, toDat, recvDat)
CHI_TLM_IN(snpIn, HnfSnp, toSnp, recvSnp)
CHI_TLM_IN(mreqIn, HnfReq, toReq, recvMemReq)
CHI_TLM_IN(mwdatIn, HnfDat, toDat, recvMemDat)

RnfTlmChannel *
RnfTlmChannelParams::create() const
{
    return new RnfTlmChannel(*this, sc_core::sc_module_name(name.c_str()));
}

} // namespace gem5
