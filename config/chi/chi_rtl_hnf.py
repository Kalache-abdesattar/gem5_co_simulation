# BSD 3-Clause License
#
# Copyright (c) 2025 Tampere University, Finland
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.


"""
gem5's side of the RTL HN-F co-simulation (doc/hnf_cosim_plan.md): cores, each with private L1s and an L2 -- the CHI RN-F -- over RtlHomeProxy,
which is the RTL HN-F in Questa (chi-hnf, scripts/cosim.sh).

    gem5.opt config/chi/chi_rtl_hnf.py --snf questa -c prog [--options "..."]
    gem5.opt config/chi/chi_rtl_hnf.py --snf gem5 --num-cpus 4 -c prog

--snf says where the memory below the HN-F is: an SN-F model in Questa, or
gem5's CHI memory controller. Start the simulator with the same --shm:
scripts/cosim.sh does both.

On x86 -c is a Linux program (SE mode). On RISC-V it is a bare-metal ELF
(sw/build), which ends by writing 1 to tohost (0x80040000) if it passed, or by
touching fromhost (0x80040040), as the litmus tests do, if it did not.

--baseline replaces the RTL HN-F with gem5's own home node, for comparison.
"""

import argparse
import os
import sys

_here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(_here, "../..")))

import m5
from m5.objects import *

from gem5.components.cachehierarchies.ruby.topologies.simple_pt2pt import (
    SimplePt2Pt,
)

import config.chi.nodes.abstract_node as abstract_node

BEAT = 32  # bytes: the HN-F's data width
abstract_node.CHI_DATA_CHANNEL_SIZE = BEAT

from config.chi.nodes.abstract_node import AbstractNode
from config.chi.nodes.memory_controller import MemoryController

ap = argparse.ArgumentParser()
ap.add_argument("-c", "--cmd", help="binary to run")
ap.add_argument("--options", default="", help="its arguments")
ap.add_argument("--tester", type=int, default=0, metavar="N",
                help="no program: gem5's Ruby random tester, N checks, over --num-cpus RN-Fs")
ap.add_argument("--rni", type=int, default=0, metavar="K",
                help="with --tester: K more RN-Fs without a cache (ReadOnce, WriteUnique)")
ap.add_argument("--tester-deadlock", type=int, default=400000,
                help="cycles without an answer that count as a deadlock")
ap.add_argument("--seed", type=int, default=1, help="of the tester")
ap.add_argument("--l1-assoc", type=int, default=8)
ap.add_argument("--l2-assoc", type=int, default=8)
ap.add_argument("--num-cpus", type=int, default=1)
ap.add_argument("--cpu-type", choices=("timing", "o3"), default="timing")
ap.add_argument("--clock", default="2GHz", help="cores and their L1 and L2")
ap.add_argument("--ruby-clock", default="1GHz", help="network and proxy")
ap.add_argument("--l1-size", default="32KiB")
ap.add_argument("--l2-size", default="256KiB")
ap.add_argument("--mem-size", default="256MiB")
ap.add_argument("--mem-type", default="SimpleMemory",
                help="--snf gem5: SimpleMemory, or a DRAM interface such as DDR4_2400_8x8")
ap.add_argument("--snf", choices=("questa", "gem5"), default="questa")
ap.add_argument("--baseline", action="store_true",
                help="gem5's own HN-F instead of the RTL")
ap.add_argument("--shm", default="/chi_hnf_0")
ap.add_argument("--child-base", type=int, default=16,
                help="node ID of the first RN-F (HNF_COSIM_CHILD_BASE)")
ap.add_argument("--hnf-clock-ps", type=int, default=1000)
ap.add_argument("--quantum-ps", type=int, default=10000)
ap.add_argument("--latency-ps", type=int, default=None, help="default: the quantum")
ap.add_argument("--rn-slots", default="4", metavar="N|SNP,RSP,DAT",
                help="flits from the HN-F that may be on their way to, or waiting at, an RN-F, per channel; 0: no limit")
ap.add_argument("--sn-slots", default="4", metavar="N|REQ,DAT",
                help="the same for the SN-F, with --snf gem5")
ap.add_argument("--snf-rd", type=int, default=40)
ap.add_argument("--snf-wr", type=int, default=20)
ap.add_argument("--snf-out", type=int, default=32)
ap.add_argument("--snf-stress", type=int, default=0)
ap.add_argument("--tlm-monitor", action="store_true",
                help="a SystemC module between the RN-F channel and the home, counting flits")
ap.add_argument("--max-ticks", type=int, default=m5.MaxTick)
args = ap.parse_args()
if not args.cmd and not args.tester:
    ap.error("-c or --tester")
if args.latency_ps is None:
    args.latency_ps = args.quantum_ps



def slots(text, n):
    v = [int(x) for x in text.split(",")]
    if len(v) == 1:
        v = v * n
    if len(v) != n or min(v) < 0:
        ap.error(f"slots: one number or {n}, not '{text}'")
    return v


rn_slots = slots(args.rn_slots, 3)
sn_slots = slots(args.sn_slots, 2)

m5.ticks.setGlobalFrequency("1THz")  # a tick is a picosecond


class CacheNode(AbstractNode):
    """One level of a core's private caches."""

    def __init__(self, network, size, assoc, level, clk_domain, ruby_system, sends_evictions=False, lock=False):
        super().__init__(network, system.cache_line_size)
        l1 = level == 1
        self.cache = RubyCache(size=size, assoc=assoc, start_index_bit=6, block_size="64B")
        self.clk_domain = clk_domain
        self.ruby_system = ruby_system
        self.use_prefetcher = False
        self.prefetcher = NULL
        self.sequencer = NULL
        self.send_evictions = sends_evictions
        # After a failed store-conditional, keep the line a while: LR/SC loops
        # must end.
        self.sc_lock_enabled = lock
        self.is_HN = False
        self.enable_DMT = False
        self.enable_DCT = False
        # No Shared Dirty: the proxy turns the HN-F's SnpClean and
        # SnpNotSharedDirty into SnpShared, which then ends Shared Clean.
        self.allow_SD = False
        self.alloc_on_seq_acc = l1
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = True
        self.alloc_on_readunique = not l1
        self.alloc_on_readonce = True
        self.alloc_on_writeback = not l1
        self.alloc_on_atomic = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = True
        self.dealloc_backinv_shared = True
        self.number_of_TBEs = 16 if l1 else 32
        self.number_of_repl_TBEs = 16 if l1 else 32
        self.number_of_snoop_TBEs = 4 if l1 else 16
        self.number_of_DVM_TBEs = 16
        self.number_of_DVM_snoop_TBEs = 4
        self.unify_repl_TBEs = False
        self.read_hit_latency = 1 if l1 else 6
        self.read_miss_latency = 1 if l1 else 6
        self.atomic_op_latency = 4
        self.write_fe_latency = 1 if l1 else 6
        self.write_be_latency = 1 if l1 else 6
        self.fill_latency = 2 if l1 else 8
        self.snp_latency = 1 if l1 else 6
        self.snp_inv_latency = 1 if l1 else 6


class NoCacheNode(CacheNode):
    """An RN-F that keeps nothing: a load is a ReadOnce, a store a WriteUnique."""

    def __init__(self, network, clk_domain, ruby_system):
        super().__init__(network, "128B", 1, 1, clk_domain, ruby_system)
        self.alloc_on_seq_acc = False
        self.alloc_on_readshared = False
        self.alloc_on_readunique = False
        self.alloc_on_readonce = False
        self.alloc_on_writeback = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        self.number_of_TBEs = 16
        self.number_of_repl_TBEs = 1
        self.number_of_snoop_TBEs = 1


class HomeNode(CacheNode):
    """gem5's own home, for --baseline."""

    def __init__(self, network, clk_domain, ruby_system, ranges):
        super().__init__(network, "1MiB", 16, 3, clk_domain, ruby_system)
        self.is_HN = True
        self.addr_ranges = ranges
        self.alloc_on_readunique = False
        self.alloc_on_readonce = True
        self.alloc_on_writeback = True
        self.dealloc_on_unique = True
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        self.number_of_TBEs = 64
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 1


system = System()
system.clk_domain = SrcClockDomain(clock=args.clock, voltage_domain=VoltageDomain())
ruby_clk = SrcClockDomain(clock=args.ruby_clock, voltage_domain=system.clk_domain.voltage_domain)
system.ruby_clk = ruby_clk
system.mem_mode = "timing"
riscv = "RiscvTimingSimpleCPU" in globals()
TOHOST, FROMHOST = 0x80040000, 0x80040040
system.mem_ranges = [AddrRange(start=0x80000000 if riscv and not args.tester else 0, size=args.mem_size)]
system.cache_line_size = 64
rtl = not args.baseline
if rtl:
    # One memory image, mapped by the SN-F in Questa too.
    system.shared_backstore = args.shm + "_mem"
    system.auto_unlink_shared_backstore = True

# ---- cores ------------------------------------------------------------------
N = args.num_cpus
if args.tester:
    from _m5.core import seedRandom
    seedRandom(args.seed)
    system.cpu = RubyTester(check_flush=False, checks_to_complete=args.tester, wakeup_frequency=10,
                            deadlock_threshold=args.tester_deadlock)
else:
    cpu_class = globals()[("Riscv" if riscv else "X86") + {"timing": "TimingSimpleCPU", "o3": "O3CPU"}[args.cpu_type]]
    system.cpu = [cpu_class(cpu_id=i) for i in range(N)]

# ---- Ruby -------------------------------------------------------------------
system.ruby = RubySystem()
ruby = system.ruby
ruby.clk_domain = ruby_clk
ruby.network = SimplePt2Pt(ruby)
ruby.number_of_virtual_networks = 4
ruby.network.number_of_virtual_networks = 4
ruby.num_of_sequencers = 2 * N + args.rni

# O3 keeps its load queue coherent by these; RISC-V's reservations are in the
# core, and broken by them: without, an SC may succeed after another hart's store.
evicts = args.cpu_type == "o3" or riscv
def caches(size, assoc, level, **kw):
    return [CacheNode(ruby.network, size, assoc, level, system.clk_domain, ruby, **kw) for _ in range(N)]


ruby.l1i = caches(args.l1_size, args.l1_assoc, 1)
ruby.l1d = caches(args.l1_size, args.l1_assoc, 1, sends_evictions=evicts, lock=riscv)
ruby.l2 = caches(args.l2_size, args.l2_assoc, 2)
rni = [NoCacheNode(ruby.network, system.clk_domain, ruby) for _ in range(args.rni)]
if rni:
    ruby.rni = rni
rnfs = list(ruby.l2) + rni

# The memory objects: gem5's to access, and the backing store's owners.
mem_objs = []
for r in system.mem_ranges:
    if args.mem_type == "SimpleMemory" or (rtl and args.snf == "questa"):
        mem_objs.append(SimpleMemory(range=r, latency="30ns", bandwidth="25GiB/s"))
    else:
        ctrl = MemCtrl()
        ctrl.dram = getattr(m5.objects, args.mem_type)(range=r)
        mem_objs.append(ctrl)
system.mem_ctrls = mem_objs

controllers = ruby.l1i + ruby.l1d + ruby.l2 + rni
mem_nodes = []
if not rtl or args.snf == "gem5":
    for r, m in zip(system.mem_ranges, mem_objs):
        node = MemoryController(ruby.network, [r], m.port)
        node.ruby_system = ruby
        node.clk_domain = ruby_clk
        mem_nodes.append(node)
    ruby.mem_nodes = mem_nodes

if rtl:
    def buf():
        return MessageBuffer()

    ids = dict(
        rnf_nids=[args.child_base + i for i in range(len(rnfs))],
        snf_in_gem5=args.snf == "gem5",
    )
    # The RN-F channel: one set of TLM2 sockets for every RN-F, and behind
    # them the RTL HN-F. Any SystemC home could be bound in its place.
    system.rnf_channel = RnfTlmChannel()
    system.rtl_home = ChiShmHome(
        shm_name=args.shm,
        clk_ps=args.hnf_clock_ps,
        quantum_ps=args.quantum_ps,
        latency_ps=args.latency_ps,
        rn_slots=rn_slots,
        sn_slots=[sn_slots[0], 0, sn_slots[1]],
        snf_rd_latency=args.snf_rd,
        snf_wr_latency=args.snf_wr,
        snf_outstanding=args.snf_out,
        snf_stress=args.snf_stress,
        **ids,
    )
    to_home = ("req", "crsp", "cdat", "crd", "mrsp", "mrdat")
    from_home = ("rsp", "dat", "snp", "mreq", "mwdat")
    if args.tlm_monitor:
        mon = system.tlm_monitor = ChiTlmMonitor()
        for s in to_home:
            setattr(mon, s + "_in", getattr(system.rnf_channel, s))
            setattr(system.rtl_home, s, getattr(mon, s + "_out"))
        for s in from_home:
            setattr(mon, s + "_in", getattr(system.rtl_home, s))
            setattr(system.rnf_channel, s, getattr(mon, s + "_out"))
    else:
        for s in to_home + from_home:
            setattr(system.rtl_home, s, getattr(system.rnf_channel, s))

    proxy = RtlHomeProxy(
        version=AbstractNode.versionCount(),
        ruby_system=ruby,
        clk_domain=ruby_clk,
        data_channel_size=BEAT,
        addr_ranges=system.mem_ranges,
        downstream_destinations=mem_nodes,
        channel=system.rnf_channel,
        rnf_versions=[int(c.version) for c in rnfs],
        tohost=[TOHOST, FROMHOST] if riscv and not args.tester else [],
        reqOut=buf(), snpOut=buf(), rspOut=buf(), datOut=buf(),
        reqIn=buf(), snpIn=buf(), rspIn=buf(), datIn=buf(),
        **ids,
    )
    for b in (proxy.reqOut, proxy.snpOut, proxy.rspOut, proxy.datOut):
        b.out_port = ruby.network.in_port
    for b in (proxy.reqIn, proxy.snpIn, proxy.rspIn, proxy.datIn):
        b.in_port = ruby.network.out_port
    if args.snf == "questa":
        # For functional accesses only: the timing ones go to the RTL's SN-F.
        proxy.memory_out_port = mem_objs[0].port
    ruby.home = proxy
else:
    ruby.home = HomeNode(ruby.network, ruby_clk, ruby, system.mem_ranges)
    ruby.home.downstream_destinations = mem_nodes
home = ruby.home
if not rtl and riscv and not args.tester:
    probe = system.probe = FuncProbe(ruby_system=ruby)
controllers = controllers + [home] + mem_nodes

if riscv and not args.tester:
    system.iobus = IOXBar()
    system.iobus.badaddr_responder = BadAddr()
    system.iobus.default = system.iobus.badaddr_responder.pio

for i in range(N):
    iseq = RubySequencer(version=2 * i, dcache=NULL, ruby_system=ruby, clk_domain=system.clk_domain)
    dseq = RubySequencer(version=2 * i + 1, dcache=ruby.l1d[i].cache, ruby_system=ruby,
                         clk_domain=system.clk_domain)
    ruby.l1i[i].sequencer = iseq
    ruby.l1d[i].sequencer = dseq
    ruby.l1i[i].downstream_destinations = [ruby.l2[i]]
    ruby.l1d[i].downstream_destinations = [ruby.l2[i]]
    ruby.l2[i].downstream_destinations = [home]
    if args.tester:
        # Both L1s read and write: the tester wants its readers and writers the same.
        for q in (iseq, dseq):
            system.cpu.cpuInstDataPort = q.in_ports
            q.no_retry_on_stall = True
            q.using_ruby_tester = True
            q.deadlock_threshold = args.tester_deadlock
        continue
    cpu = system.cpu[i]
    cpu.icache_port = iseq.in_ports
    cpu.dcache_port = dseq.in_ports
    cpu.mmu.connectWalkerPorts(dseq.in_ports, dseq.in_ports)
    cpu.createInterruptController()
    if riscv:
        # Speculation goes anywhere: what is not memory gets an error.
        dseq.connectIOPorts(system.iobus)
        iseq.connectIOPorts(system.iobus)
    else:
        cpu.interrupts[0].pio = dseq.interrupt_out_port
        cpu.interrupts[0].int_requestor = dseq.in_ports
        cpu.interrupts[0].int_responder = dseq.interrupt_out_port

for k, node in enumerate(rni):
    seq = RubySequencer(version=2 * N + k, dcache=NULL, ruby_system=ruby, clk_domain=system.clk_domain)
    node.sequencer = seq
    node.downstream_destinations = [home]
    system.cpu.cpuInstDataPort = seq.in_ports
    seq.no_retry_on_stall = True
    seq.using_ruby_tester = True
    seq.deadlock_threshold = args.tester_deadlock
if args.tester:
    system.cpu.num_cpus = 2 * N + args.rni
    # Messages delayed at random, so that they pass each other.
    ruby.randomization = True

ruby.network.connectControllers(controllers)
ruby.network.setup_buffers()
ruby.sys_port_proxy = RubyPortProxy(ruby_system=ruby)
system.system_port = ruby.sys_port_proxy.in_ports

# ---- the program --------------------------------------------------------------
if args.tester:
    pass
elif riscv:
    system.workload = RiscvBareMetal(bootloader=args.cmd)
    for cpu in system.cpu:
        cpu.createThreads()
else:
    system.workload = SEWorkload.init_compatible(args.cmd)
    process = Process(pid=100, executable=args.cmd, cmd=[args.cmd] + args.options.split())
    for cpu in system.cpu:
        cpu.workload = process
        cpu.createThreads()

root = Root(full_system=riscv and not args.tester, system=system)
if rtl:
    root.systemc_kernel = SystemC_Kernel()
m5.instantiate()
print(f"[chi_rtl_hnf] {N} x {'tester' if args.tester else args.cpu_type}{f' + {args.rni} without caches' if args.rni else ''}, "
      + (f"RTL HN-F, SN-F in {args.snf}" if rtl else "gem5's HN-F"))
if riscv and not rtl and not args.tester:
    # No proxy to notice the line: m5's own view of memory, every so often.
    event = None
    while m5.curTick() < args.max_ticks:
        event = m5.simulate(min(1000000, args.max_ticks - m5.curTick()))
        if event.getCause() != "simulate() limit reached":
            break
        if probe.peek(TOHOST) or probe.peek(FROMHOST):
            break
else:
    event = m5.simulate(args.max_ticks)
cause, code, tick = event.getCause(), event.getCode(), m5.curTick()
if riscv and not rtl and not args.tester:
    value = probe.peek(TOHOST)
    cause += f"; tohost = {value:#x}"
done = (riscv and not rtl and not args.tester and value == 1) or cause == "Ruby Tester completed" or cause == "exiting with last active thread context" and code == 0
if cause.startswith("tohost"):
    # The first request for the line has gone out; the store is yet to be done.
    m5.simulate(20000000)
    value = home.peek(TOHOST)
    cause += f" = {value:#x}"
    done = value == 1
m5.stats.dump()
errors = 0
if rtl:
    sim = system.rtl_home.finish()
    errors = -1 if sim < 0 else sim + home.errorCount()
if rtl and args.tlm_monitor:
    print(system.tlm_monitor.report(), end="")
print(f"[chi_rtl_hnf] {cause} (exit code {code}) at tick {tick}, {errors} errors")
ok = done and errors == 0
print(("PASS" if ok else "FAIL") + " - chi_rtl_hnf")
sys.exit(0 if ok else 1)
