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

# The RTL HN-F as gem5's home node: see RtlHomeProxy.hh.

from m5.objects.CHIGeneric import CHIGenericController
from m5.objects.RnfTlmChannel import RnfTlmChannel
from m5.params import *
from m5.SimObject import SimObject
from m5.util.pybind import *


class RtlHomeProxy(CHIGenericController):
    type = "RtlHomeProxy"
    cxx_header = "RtlHomeProxy.hh"
    cxx_class = "gem5::ruby::RtlHomeProxy"
    cxx_exports = [
        # Errors found: wrong data, RespErr.
        PyBindMethod("errorCount"),
        # The 8 bytes at an address, wherever they are by now.
        PyBindMethod("peek"),
    ]

    # Programs without an operating system end by touching one of these
    # lines: the simulation loop exits with "tohost 0x..." when the first
    # request for one comes. The value is then for peek().
    tohost = VectorParam.Addr([], "Lines that end the run")
    channel = Param.RnfTlmChannel("The sockets")
    # Versions, not the controllers: they name this as their downstream.
    rnf_versions = VectorParam.Int(
        "Versions of the RN-F caches, in child-link order"
    )
    rnf_nids = VectorParam.Int("Their CHI node IDs")
    hnf_nid = Param.Int(4, "The HN-F's node ID, child face")
    hnf_up_nid = Param.Int(5, "The HN-F's node ID, parent face")
    snf_nid = Param.Int(6, "The SN-F's node ID")
    snf_in_gem5 = Param.Bool(
        False, "The SN-F is gem5's memory controller, not the simulator's"
    )


class FuncProbe(SimObject):
    """Reads memory as a functional access does, for a config without a proxy."""

    type = "FuncProbe"
    cxx_header = "RtlHomeProxy.hh"
    cxx_class = "gem5::ruby::FuncProbe"
    cxx_exports = [PyBindMethod("peek")]

    ruby_system = Param.RubySystem("")
