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

// ChiTlmMonitor — between RnfTlmChannel and a home, on the same sockets: passes
// every flit on as it is, counts them by RN-F (the SrcID of what goes to the
// home, the TgtID of what comes from it), and prints them with --debug-flags=
// RtlHome. Needs nothing from either side: whatever can be bound to the
// sockets can have this in front of it.

#ifndef __CHI_VIP_CHI_TLM_MONITOR_HH__
#define __CHI_VIP_CHI_TLM_MONITOR_HH__

#include <list>
#include <map>
#include <memory>
#include <string>

#include "chi_tlm_flits.hh"
#include "params/ChiTlmMonitor.hh"
#include "systemc/ext/core/sc_module.hh"
#include "systemc/ext/core/sc_module_name.hh"
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include "systemc/tlm_port_wrapper.hh"

namespace gem5
{

class ChiTlmMonitor : public sc_core::sc_module
{
  public:
    static constexpr unsigned Width = 256;

    ChiTlmMonitor(const ChiTlmMonitorParams &p,
                  const sc_core::sc_module_name &name);

    // Flits seen, as text: one line per RN-F.
    std::string report() const;

    Port &gem5_getPort(const std::string &if_name, int idx = -1) override;

  private:
    // One channel through: in, look, out.
    struct Link
    {
        ChiTlmMonitor &mon;
        const std::string what;
        const bool toHome;
        tlm_utils::simple_target_socket<Link, Width> in;
        tlm_utils::simple_initiator_socket<Link, Width> out;
        sc_gem5::TlmTargetWrapper<Width> inPort;
        sc_gem5::TlmInitiatorWrapper<Width> outPort;

        Link(ChiTlmMonitor &m, const std::string &base,
             const std::string &what, bool to_home);
        void b_transport(chi_tlm::Payload &gp, sc_core::sc_time &t);
        std::string name() const { return mon.name(); }
    };
    std::map<std::string, std::unique_ptr<Link>> links;

    // [node][channel]
    std::map<int, std::map<std::string, uint64_t>> counts;
    void look(const Link &l, const chi_tlm::Payload &gp);
};

} // namespace gem5

#endif // __CHI_VIP_CHI_TLM_MONITOR_HH__
