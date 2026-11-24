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

// RnfTlmChannel — the RN-F channel, gem5's end: one set of TLM2 sockets for
// every RN-F of RtlHomeProxy, each flit with its RN-F's node ID. The payloads
// are chi_tlm_flits.hh's. Any SystemC home may be bound to them; ChiShmHome is
// the RTL HN-F.
//
// Transport is blocking and takes no time: the other side keeps the channel's
// timing. Flits to gem5 may come at any time; one is acted on in the call. Each
// has taken a slot of its node's, and `crd` says when that is free again.

#ifndef __CHI_VIP_RNF_TLM_CHANNEL_HH__
#define __CHI_VIP_RNF_TLM_CHANNEL_HH__

#include <string>

#include "chi_tlm_flits.hh"
#include "params/RnfTlmChannel.hh"
#include "systemc/ext/core/sc_module.hh"
#include "systemc/ext/core/sc_module_name.hh"
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include "systemc/tlm_port_wrapper.hh"

namespace gem5
{

class RnfTlmChannel : public sc_core::sc_module
{
  public:
    static constexpr unsigned Width = 256;

    // Who sends and takes the flits: RtlHomeProxy.
    class User
    {
      public:
        virtual ~User() = default;
        virtual void recvRsp(const chi_tlm::HnfRsp &m) = 0;
        virtual void recvDat(const chi_tlm::HnfDat &m) = 0;
        virtual void recvSnp(const chi_tlm::HnfSnp &m) = 0;
        virtual void recvMemReq(const chi_tlm::HnfReq &m) = 0;
        virtual void recvMemDat(const chi_tlm::HnfDat &m) = 0;
    };

    RnfTlmChannel(const RnfTlmChannelParams &p,
                  const sc_core::sc_module_name &name);

    void setUser(User *u) { user = u; }

    void sendReq(const chi_tlm::HnfReq &m);
    void sendRsp(const chi_tlm::HnfRsp &m);
    void sendDat(const chi_tlm::HnfDat &m);
    void sendCrd(const chi_tlm::HnfCrd &m);
    void sendMemRsp(const chi_tlm::HnfRsp &m);
    void sendMemDat(const chi_tlm::HnfDat &m);

    Port &gem5_getPort(const std::string &if_name, int idx = -1) override;

  private:
    using Initiator =
        tlm_utils::simple_initiator_socket<RnfTlmChannel, Width>;
    using Target = tlm_utils::simple_target_socket<RnfTlmChannel, Width>;

    User *user = nullptr;

    Initiator req, crsp, cdat, crd, mrsp, mrdat;
    Target rsp, dat, snp, mreq, mwdat;
    sc_gem5::TlmInitiatorWrapper<Width> reqPort, crspPort, cdatPort,
        crdPort, mrspPort, mrdatPort;
    sc_gem5::TlmTargetWrapper<Width> rspPort, datPort, snpPort, mreqPort,
        mwdatPort;

    void send(Initiator &s, chi_tlm::Payload &gp);
    void rspIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void datIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void snpIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void mreqIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void mwdatIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
};

} // namespace gem5

#endif // __CHI_VIP_RNF_TLM_CHANNEL_HH__
