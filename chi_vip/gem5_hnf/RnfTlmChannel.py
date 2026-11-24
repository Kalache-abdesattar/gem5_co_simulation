# Copyright (c) 2025-2026 Abdesattar Kalache <abdesattar.kalache@tuni.fi>
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

# The RN-F channel as TLM2 sockets, and the RTL HN-F behind them: see
# RnfTlmChannel.hh and ChiShmHome.hh. In the config, bind the two:
#
#     for s in SOCKETS: setattr(home, s, getattr(channel, s))

from m5.objects.SystemC import SystemC_ScModule
from m5.objects.Tlm import (
    TlmInitiatorSocket,
    TlmTargetSocket,
)
from m5.params import *
from m5.proxy import *
from m5.util.pybind import *

WIDTH = 256  # bits: the DAT flit's data


class RnfTlmChannel(SystemC_ScModule):
    """gem5's end: every RN-F of RtlHomeProxy, on one set of sockets."""

    type = "RnfTlmChannel"
    cxx_class = "gem5::RnfTlmChannel"
    cxx_header = "RnfTlmChannel.hh"
    override_create = True

    # to the home
    req = TlmInitiatorSocket(WIDTH, "REQ")
    crsp = TlmInitiatorSocket(WIDTH, "RSP: CompAck, SnpResp")
    cdat = TlmInitiatorSocket(WIDTH, "DAT: write data, SnpRespData")
    crd = TlmInitiatorSocket(WIDTH, "slots freed, for the flits from it")
    # from it
    rsp = TlmTargetSocket(WIDTH, "RSP")
    dat = TlmTargetSocket(WIDTH, "DAT: CompData")
    snp = TlmTargetSocket(WIDTH, "SNP")
    # the home's own requests, of an SN-F in gem5
    mreq = TlmTargetSocket(WIDTH, "SN-F REQ")
    mwdat = TlmTargetSocket(WIDTH, "SN-F write data")
    mrsp = TlmInitiatorSocket(WIDTH, "SN-F RSP")
    mrdat = TlmInitiatorSocket(WIDTH, "SN-F read data")


class ChiShmHome(SystemC_ScModule):
    """The RTL HN-F: the sockets' other side, over shared memory."""

    type = "ChiShmHome"
    cxx_class = "gem5::ChiShmHome"
    cxx_header = "ChiShmHome.hh"
    override_create = True
    cxx_exports = [
        # Tell the simulator of the HN-F that gem5 is done and wait for it to
        # end. Returns the errors it found, -1 if it died.
        PyBindMethod("finish"),
    ]

    req = TlmTargetSocket(WIDTH, "REQ")
    crsp = TlmTargetSocket(WIDTH, "RSP: CompAck, SnpResp")
    cdat = TlmTargetSocket(WIDTH, "DAT: write data, SnpRespData")
    crd = TlmTargetSocket(WIDTH, "slots freed")
    rsp = TlmInitiatorSocket(WIDTH, "RSP")
    dat = TlmInitiatorSocket(WIDTH, "DAT: CompData")
    snp = TlmInitiatorSocket(WIDTH, "SNP")
    mreq = TlmInitiatorSocket(WIDTH, "SN-F REQ")
    mwdat = TlmInitiatorSocket(WIDTH, "SN-F write data")
    mrsp = TlmTargetSocket(WIDTH, "SN-F RSP")
    mrdat = TlmTargetSocket(WIDTH, "SN-F read data")

    system = Param.System(Parent.any, "For the backing store's ranges")
    shm_name = Param.String("/chi_hnf_0", "POSIX shm segment")
    rnf_nids = VectorParam.Int("The RN-Fs' node IDs, in child-link order")
    hnf_nid = Param.Int(4, "The HN-F's node ID, child face")
    hnf_up_nid = Param.Int(5, "The HN-F's node ID, parent face")
    snf_nid = Param.Int(6, "The SN-F's node ID")
    snf_in_gem5 = Param.Bool(
        False, "The SN-F is gem5's memory controller, not the simulator's"
    )
    clk_ps = Param.UInt64(1000, "The HN-F's clock period")
    quantum_ps = Param.UInt64(10000, "Time quantum; 0: no barrier")
    latency_ps = Param.UInt64(
        10000, "Channel latency each way, at least a quantum"
    )
    # How many flits from the HN-F may be on their way to, or waiting at, each
    # RN-F (SNP, RSP, DAT) and gem5's SN-F (REQ, none, DAT); 0: no limit.
    rn_slots = VectorParam.UInt32([4, 4, 4], "per RN-F: SNP, RSP, DAT")
    sn_slots = VectorParam.UInt32([4, 0, 4], "of the SN-F: REQ, -, DAT")
    snf_rd_latency = Param.UInt32(40, "SN-F in the simulator, HN-F clocks")
    snf_wr_latency = Param.UInt32(20, "SN-F in the simulator, HN-F clocks")
    snf_outstanding = Param.UInt32(32, "SN-F in the simulator")
    snf_stress = Param.UInt32(0, "SN-F in the simulator, per cent")
    snf_seed = Param.UInt32(1, "SN-F in the simulator")


class ChiTlmMonitor(SystemC_ScModule):
    """Between the two: counts the flits by RN-F, and can print them."""

    type = "ChiTlmMonitor"
    cxx_class = "gem5::ChiTlmMonitor"
    cxx_header = "ChiTlmMonitor.hh"
    override_create = True
    cxx_exports = [PyBindMethod("report")]

    # each channel through: *_in from its sender, *_out to its receiver
    req_in = TlmTargetSocket(WIDTH, "REQ")
    req_out = TlmInitiatorSocket(WIDTH, "REQ")
    crsp_in = TlmTargetSocket(WIDTH, "CRSP")
    crsp_out = TlmInitiatorSocket(WIDTH, "CRSP")
    cdat_in = TlmTargetSocket(WIDTH, "CDAT")
    cdat_out = TlmInitiatorSocket(WIDTH, "CDAT")
    crd_in = TlmTargetSocket(WIDTH, "CRD")
    crd_out = TlmInitiatorSocket(WIDTH, "CRD")
    mrsp_in = TlmTargetSocket(WIDTH, "MRSP")
    mrsp_out = TlmInitiatorSocket(WIDTH, "MRSP")
    mrdat_in = TlmTargetSocket(WIDTH, "MRDAT")
    mrdat_out = TlmInitiatorSocket(WIDTH, "MRDAT")
    rsp_in = TlmTargetSocket(WIDTH, "RSP")
    rsp_out = TlmInitiatorSocket(WIDTH, "RSP")
    dat_in = TlmTargetSocket(WIDTH, "DAT")
    dat_out = TlmInitiatorSocket(WIDTH, "DAT")
    snp_in = TlmTargetSocket(WIDTH, "SNP")
    snp_out = TlmInitiatorSocket(WIDTH, "SNP")
    mreq_in = TlmTargetSocket(WIDTH, "MREQ")
    mreq_out = TlmInitiatorSocket(WIDTH, "MREQ")
    mwdat_in = TlmTargetSocket(WIDTH, "MWDAT")
    mwdat_out = TlmInitiatorSocket(WIDTH, "MWDAT")
