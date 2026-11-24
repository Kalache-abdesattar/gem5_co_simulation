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

// ChiShmHome — the RTL HN-F, as a SystemC home: the other side of
// RnfTlmChannel's sockets, over the shared memory of chi_hnf_ipc.hh to the
// simulator that runs it. It keeps the channel's time: a flit is seen
// latency_ps after it was sent, and at each multiple of the quantum the two
// simulators wait for each other. What comes from the HN-F is counted against
// the slots of the node it is for (chi_hnf_ipc.hh).

#ifndef __CHI_VIP_CHI_SHM_HOME_HH__
#define __CHI_VIP_CHI_SHM_HOME_HH__

#include <array>
#include <deque>
#include <map>
#include <string>

#include "chi_tlm_flits.hh"
#include "params/ChiShmHome.hh"
#include "systemc/ext/core/sc_event.hh"
#include "systemc/ext/core/sc_module.hh"
#include "systemc/ext/core/sc_module_name.hh"
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include "systemc/tlm_port_wrapper.hh"

namespace gem5
{

class ChiShmHome : public sc_core::sc_module
{
  public:
    static constexpr unsigned Width = 256;

    ChiShmHome(const ChiShmHomeParams &p,
               const sc_core::sc_module_name &name);
    ~ChiShmHome();
    SC_HAS_PROCESS(ChiShmHome);

    int finish();

    Port &gem5_getPort(const std::string &if_name, int idx = -1) override;

  protected:
    void end_of_elaboration() override;
    void start_of_simulation() override;

  private:
    using Initiator = tlm_utils::simple_initiator_socket<ChiShmHome, Width>;
    using Target = tlm_utils::simple_target_socket<ChiShmHome, Width>;

    const ChiShmHomeParams &params;
    uint64_t quantum, latency;
    chi_tlm::ChiHnfShmLayout *shm = nullptr;
    bool finished = false;
    int result = 0;

    Target req, crsp, cdat, crd, mrsp, mrdat;
    Initiator rsp, dat, snp, mreq, mwdat;
    sc_gem5::TlmTargetWrapper<Width> reqPort, crspPort, cdatPort, crdPort,
        mrspPort, mrdatPort;
    sc_gem5::TlmInitiatorWrapper<Width> rspPort, datPort, snpPort, mreqPort,
        mwdatPort;

    void reqIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void crspIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void cdatIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void crdIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void mrspIn(chi_tlm::Payload &gp, sc_core::sc_time &t);
    void mrdatIn(chi_tlm::Payload &gp, sc_core::sc_time &t);

    // From the rings, waiting for their time.
    std::deque<chi_tlm::HnfRsp> qRsp;
    std::deque<chi_tlm::HnfDat> qDat, qMwdat;
    std::deque<chi_tlm::HnfSnp> qSnp;
    std::deque<chi_tlm::HnfReq> qMreq;

    // Slots taken, by node and channel: a flit of the HN-F's takes one when it
    // is seen here, though it has had it since it left its link.
    std::map<int, std::array<uint32_t, chi_tlm::HNF_NUM_CH>> taken;
    void take(int nid, chi_tlm::HnfSlotCh ch);

    sc_core::sc_event barrierEvent, deliverEvent;
    void barrier();
    void deliver();
    void scheduleDelivery();
    uint64_t now() const;
    uint64_t due(uint64_t ps) const { return quantum ? ps + latency : 0; }
    void send(Initiator &s, chi_tlm::Payload &gp);
};

} // namespace gem5

#endif // __CHI_VIP_CHI_SHM_HOME_HH__
