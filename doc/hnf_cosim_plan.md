# Plan: the RTL HN-F against gem5 RN-Fs

> Status, 2026-11-23: works in both modes, on x86 (SE) and RISC-V (bare-metal),
> timing and O3 cores, up to 8 RN-Fs: the simulator (chi-hnf
> `verification/cosim`), the proxy and the TLM2 channel (`chi_vip/gem5_hnf`),
> the config (`config/chi/chi_rtl_hnf.py`), programs and runners
> (`chi_vip/test/hnf_programs`). `scripts/cosim.sh gem5 ...` in chi-hnf runs
> both sides. gem5's Ruby random tester (`--tester N`, `--rni K` for cacheless
> RN-Fs) found one hang of the RTL under load, since fixed: chi-hnf
> `verification/cosim/KNOWN_ISSUES.md`. Not done: far atomics (gem5 carries them
> as functions, not opcodes), the HN-F under gem5's HN-F (step 6), PARSEC.

The co-simulation so far puts gem5 at the home: gem5's Ruby HN-F and memory,
an RTL RN-F (CVA6) in Questa ([cosim_architecture.md](cosim_architecture.md)).
This plan turns it round: the **RTL HN-F** (`hnf_top`, chi-hnf) in Questa, and
gem5's CPUs and their CHI RN-F caches above it, reaching it through **one
shared channel** — a single SystemC TLM2 socket set behind which several
RN-Fs, each with its own SrcID, are multiplexed.

Below the HN-F is an SN-F, and the co-simulation runs in **two modes**:

| mode | SN-F | the HN-F's parent link |
|---|---|---|
| `gem5` | gem5's CHI memory controller and DRAM model | crosses to gem5 over the rings |
| `questa` | an SN-F in the testbench | stays in Questa |

The mode is a run-time choice of one Questa build (§6); the RN-F side is the
same in both.

Most of the machinery exists: the shm rings and the futex quantum barrier
(`chi_ipc`), the opcode tables and message packing (`CHI_VIP_Controller`,
`VIPController`), the config hierarchy, the Questa build flow. What is new is
a home-side proxy in gem5, the multiplexed channel record, and a Questa
adapter that spreads it over the HN-F's point-to-point child links.

## 1. Topology

```
 gem5 process                                    vsim process
 ┌──────────────────────────────────┐            ┌──────────────────────────────────────────────┐
 │ CPU0 ─ RN-F cache (SrcID 0x10)   │            │                                              │
 │ CPU1 ─ RN-F cache (SrcID 0x11)   │            │  channel   ┌─ chi_link_rn_port ─┐            │
 │  ...       │ Ruby CHI network    │            │  adapter ──┼─ chi_link_rn_port ─┼─ c_in/c_out│
 │            ▼                     │   muxed    │  (SV+DPI)  └─ ...  (NumRnf)    ─┘   hnf_top  │
 │ RtlHomeProxy  ◄─ TLM2 socket set ├─ channel ─►│                                    (Root=1)  │
 │            │                     │  (shm +    │                                   p_in/p_out │
 │            │                     │   barrier) │                          chi_link_hn_port    │
 │            │                     │            │                                  │           │
 │            │                     │            │                         snf_mode │           │
 │            │                     │            │                 ┌── gem5 ────────┤           │
 │            │                     │  SN-F leg  │                 ▼                ▼ questa    │
 │            └──── mode gem5 ──────┼────────────┼──────────  chi_snf_ipc     chi_snf_model     │
 │                  │               │            │            (rings)               │           │
 │                  ▼               │            │                                  │           │
 │ CHI memory controller (SN-F)     │            │                                  │ DPI       │
 │ DRAM model                       │            │                                  │           │
 │                  │               │            │                                  │           │
 └──────────────────┼───────────────┘            └──────────────────────────────────┼───────────┘
                    ▼                                                               ▼
          ┌───────────────────────────────────────────────────────────────────────────────┐
          │  gem5's backing store, a POSIX shm file (System.shared_backstore): one image  │
          └───────────────────────────────────────────────────────────────────────────────┘
```

Both modes store into **one memory image**, gem5's backing store. gem5 loads
the program there before time starts, so the Questa SN-F needs no image of
its own, no load step and no copy that could go stale. What differs between
the modes is who speaks CHI to the HN-F and who decides the timing.

## 2. What is reused, what is new

| piece | source | change |
|---|---|---|
| shm segment, SPSC rings, futex quantum barrier | `chi_vip/ipc/chi_ipc.*` | records and ring template as they are (the snoop record already has `tgt_id`); `ChiHnfShmLayout` (`chi_hnf_ipc.hh`) beside `ChiShmLayout`, whose offsets are pinned: RN-F rings in the other direction, SN-F rings, a header (§6) |
| opcode tables gem5 ↔ CHI | `sc/chi_vip_controller.cc`, `VIPController.cc` | reused as they are; the request direction is reversed (gem5 sends requests) |
| CHI message pack/unpack, multi-beat data | `CHI_VIP_Controller`, `test_multibeat` | reused; beats of 256 bits (the HN-F's `CHI_DATA_WIDTH`), 2 per line |
| `VIPController` skeleton (`wakeup()` drain loop, txn maps, idle backoff) | gem5 `protocol/chi/vip/` | copied into `RtlHomeProxy`, roles swapped |
| RN-F hierarchies | `config/chi/l3_cache_hierarchy.py` | the RN-F caches' `downstream_destinations` point at the proxy |
| CHI link endpoints (credits, flit packing, link activation) | chi-hnf `chi_link_rn_port`, `chi_link_hn_port` | the Questa adapter talks valid/ready to them; L-credits come for free |
| Questa build (bundled gcc, `ld` patch) | `chi_vip/Makefile` | a new target for the HN-F testbench |
| **new** `RtlHomeProxy` | gem5 | §4 |
| one memory image in both processes | gem5 `System.shared_backstore` | set in the config; Questa maps the file (§5.3) |
| memory behaviour, atomics | chi-hnf `tb_hnf_core_rand`'s root memory, `atomic_apply` | the basis of `chi_snf_model` |
| **new** channel adapter and testbench `tb_hnf_cosim.sv` | Questa | §5 |
| **new** `chi_snf_ipc.sv`, `chi_snf_model.sv` | Questa | the two SN-F modes, §5.3 |
| **new** config `config/chi/chi_rtl_hnf.py` | gem5 | CPUs + RN-Fs + proxy + memory controller |

## 3. The channel

One logical channel, three flit kinds each way, all RN-Fs on it:

| direction | REQ | RSP | DAT | SNP |
|---|---|---|---|---|
| RN-Fs → HN-F | requests | CompAck, SnpResp | write data, SnpRespData(Ptl) | — |
| HN-F → RN-Fs | — | Comp, CompDBIDResp, DBIDResp, RetryAck, PCrdGrant, ReadReceipt | CompData | snoops |

Each record is the CHI flit's fields (`ChiIpcReq/Rsp/Dat/Snp`, already
defined) with its SrcID and TgtID. A snoop flit has no TgtID in CHI — on the
HN-F's point-to-point links the link is the target — so the snoop record
carries the target node in its `tgt_id` field, as the existing one does.

- **Time:** each record has the time it was sent, and is seen `latency_ps`
  later, at least a quantum. Both sides wait for each other at every multiple
  of the quantum, so a run is repeatable whatever the host does
  (`chi_hnf_ipc.hh`). This is stricter than the RN-F work's barrier, where a
  side may be up to a quantum ahead and sees a record when it finds it.
- **Ordering:** FIFO per channel kind, as a CHI link; none across kinds.
- **Flow control:** towards the HN-F, ring capacity only; what the HN-F's
  L-Credits hold back waits in the Questa adapter. From the HN-F, each RN-F has
  a few slots per channel (`--rn-slots`, 4), as has the SN-F in gem5
  (`--sn-slots`): the adapter takes a flit off a link only into a free one, so
  otherwise the HN-F gets no L-Credits and its queues fill. A slot goes with the
  Ruby message made of the flit and is freed when the cache takes that out of
  its buffer; a `HnfCrd` record says so, with a time like any other.
- **TLM2 view:** the channel is one set of TLM2 sockets, all RN-Fs on it, in
  gem5 (its own SystemC kernel):

```
 RtlHomeProxy ── RnfTlmChannel ══ sockets ══ ChiShmHome ── shm ── Questa
 (Ruby CHI)      req crsp cdat crd ──►                      rings, barrier
                 rsp dat snp    ◄──
                 mreq mwdat     ◄──   the SN-F leg, with the
                 mrsp mrdat     ──►   memory in gem5
```

  - 256 bits wide, blocking transport, one payload per flit, no time of its
    own: the home keeps the channel's timing. The flit is in SCC's CHI
    extensions (`chi_ctrl_extension`, `chi_data_extension`,
    `chi_snp_extension`), as in `CHI_VIP_Controller`; data and byte enables are
    the payload's. A snoop's RN-F is in the extension's `resp.tgt_id`, a field
    no SNP flit has (`chi_tlm_flits.hh`).
  - The sockets are ports in the Python config (`TlmInitiatorSocket`,
    `TlmTargetSocket`), so any SystemC home can be bound to `RnfTlmChannel`, or
    anything put between: `--tlm-monitor` puts in `ChiTlmMonitor`, which counts
    the flits of each SrcID.
  - `ChiShmHome` is the RTL: shared memory, barrier, header. `RtlHomeProxy`
    knows nothing of it.
  - SCC's headers compile against gem5's SystemC with one typedef
    (`sc_core::sc_type_index`).
  - Checked against the version that wrote the rings directly: with arrival
    times rounded as it did, the same runs end at the same picosecond; a flit
    is now acted on when it arrives rather than at gem5's next clock edge.

## 4. gem5: `RtlHomeProxy`

A `CHIGenericController` (`MachineType_Cache`, `is_HN`), named in every RN-F
cache's `downstream_destinations`; its `addr_ranges` cover all of memory. One
`wakeup()` loop, as `VIPController`: Ruby in-buffers → channel, channel →
Ruby out-buffers.

The SN-F leg follows the mode:
- **`gem5`**: the proxy's `downstream_destinations` is the memory controllers;
  a message from one of them belongs to the SN-F leg, one from a cache to an
  RN-F.
- **`questa`**: no CHI memory controller in the network and no SN-F rings
  used. The memory object stays, on the proxy's `memory_out_port`, because it
  owns the backing store and answers functional accesses (§5.5); it gets no
  timing traffic.

**Identities.** gem5 addresses machines, CHI nodes. The proxy maps each RN-F
`MachineID` to a node ID — the list is `hnf_top`'s `ChildNodeIds`, generated
by the config into a file the testbench reads — and the memory controller to
`ParentNodeId`.

**Transaction IDs.** gem5's CHI messages match by address (`usesTxnId` is
false), the HN-F by TxnID and DBID. The proxy keeps:

| map | key | value | filled by | used for |
|---|---|---|---|---|
| request TxnID | (RN-F, address) | TxnID, 8 bits, free per RN-F | a request to the HN-F | the HN-F's responses back to the right gem5 request |
| DBID | (RN-F, address) | the HN-F's DBID | Comp, CompData, CompDBIDResp, DBIDResp | the RN-F's CompAck and write data |
| snoop TxnID | (RN-F, address) | the snoop's TxnID | a snoop to the RN-F | its SnpResp(Data) |
| SN-F TxnID (mode `gem5`) | address | the HN-F's TxnID | ReadNoSnp, WriteNoSnp from the HN-F | memory's answers back |

(RN-F, address) is unique: a gem5 RN-F has one transaction per line, and one
snoop per line.

**Data.** A gem5 `DataBlock` and byte mask ↔ two 256-bit beats with DataID and
BE; partial data (WriteBackPtl, SnpRespDataPtl) by its mask.

**Opcode audit**, against what gem5's CHI cache sends (`CHI-cache-actions.sm`)
and what the HN-F serves (`req_class`):

| gem5 sends | the HN-F | plan |
|---|---|---|
| ReadShared, ReadNotSharedDirty, ReadUnique, ReadOnce, CleanUnique, Evict, WriteBackFull/Ptl, WriteCleanFull, WriteEvictFull, WriteUniqueFull/Ptl, ReadNoSnp, WriteNoSnp(Ptl) | served | — |
| ReadClean | served | the gem5 build's `CHIRequestType` lacks it (README limitation); not sent |
| MakeReadUnique (CHI-E) | not served: NDERR | never sent: gem5's caches only pass it on from above, and nothing above an RN-F here sends it |
| atomics | passed to the SN-F | mode `gem5`: gem5's memory controller performs none, so near atomics only (`policy_type = 0`, as the configs set). Mode `questa`: the SN-F performs them; far atomics can be tested |
| DVM | NDERR (no MN) | DVM off in the config |
| SnpShared, SnpUnique, SnpCleanInvalid, SnpOnce: all its caches know | sends SnpClean, SnpMakeInvalid and SnpShared to Shared copies too, and may snoop a copy already given up | the proxy tracks what each RN-F has (I, SC, Unique): SnpClean → SnpShared (the caches have allow_SD off, so it ends SC); SnpMakeInvalid → SnpCleanInvalid, its data dropped; a SnpShared of an SC copy is answered for it (or SnpOnce, if its data is asked for); a snoop of a line it does not have is answered SnpResp_I |
| expects `stale` on the completion of a request a snoop overtook | no such thing in CHI | set from what the RN-F has by then |
| acknowledges the first data message of a read | CompAck | held until the second is delivered |

**Retries.** RetryAck and PCrdGrant pass through; the HN-F uses PCrdType 0,
which `CHIResponseMsg` cannot carry anyway.

### 4.1 The SN-F leg in mode `gem5`

gem5's memory controller (`CHI-mem.sm`) is not a general CHI SN-F. The proxy
makes up the difference:

| gem5's memory controller | the HN-F | the proxy |
|---|---|---|
| returns the whole line for any read | expects the beats `Size` asks for | drops the beats not asked for |
| answers `CompData_UC` | takes any Resp from memory, tested with I only | passes it; step 2 is the first test of UC here |
| a write is done when the bytes received equal `accSize`, and those must be contiguous | WriteNoSnpPtl may have any byte enables | refused (panic): nothing gem5's RN-Fs send makes the HN-F write or read part of a line |
| no ReadReceipt for ReadNoSnp | waits for one on an Endpoint-ordered read | none needed: gem5's RN-Fs send no Order; asserted |
| RetryAck and PCrdGrant, by address | by TxnID and PCrdType | maps the address back; PCrdType 0 |
| no atomics | passes them on | asserted none |

## 5. Questa: adapter and testbench

### 5.1 Testbench

`tb_hnf_cosim.sv`: `hnf_top` (`Root = 1`, `NumRnf` and `ChildNodeIds` from
the config), a `chi_link_rn_port` on each child link and a `chi_link_hn_port`
on the parent link — the RN-F and SN-F ends of the links. The adapter stands
behind the child ports; behind the parent port are both SN-Fs, the mode
connecting one of them (§5.3).

### 5.2 Adapter, in SystemVerilog with DPI-C

No SystemC is needed on this side: the transport is the shm rings, reached
through DPI imports (`ch_pop_req(...)`, `ch_push_snp(...)`, ...). It also
avoids the SC→SV port truncation the RN-F work ran into (only 32 bits of a
wide `sc_lv` crossed, hence the DPI bypass in `questa_top_ipc_wrap.sv`).

Each cycle:
- inbound: pop REQ, RSP, DAT records; the child link is the one whose
  `ChildNodeIds` entry is the SrcID; offer the flit to that link's port.
- outbound: each child link's RSP and DAT (their TgtID names the RN-F) and SNP
  (the link names it: the record's `tgt_id`) are pushed, round-robin over the
  links.
- at each quantum boundary: a blocking DPI call into the futex barrier.

### 5.3 The two SN-Fs

Both have the same ports: the valid/ready side of the parent
`chi_link_hn_port` (REQ and DAT in, RSP and DAT out). The link, its credits
and everything above it do not know which one is connected. The other sees no
traffic, and asserts so.

**`chi_snf_ipc`** (mode `gem5`): REQ and DAT to the SN-F rings, RSP and DAT
back.

**`chi_snf_model`** (mode `questa`): a behavioural SN-F.
- *Serves* ReadNoSnp, WriteNoSnpFull, WriteNoSnpPtl and all atomics, with any
  size and byte enables; anything else, or SnpAttr or ExpCompAck set, fails
  the run — the check `tb_hnf_core_rand` makes of a root HN-F's requests.
- *Answers* with what CHI allows an SN-F: CompDBIDResp, or DBIDResp with a
  later Comp; ReadReceipt for an ordered read; Endpoint Order kept; requests
  to one line served in order.
- *Timing*: read and write latency, beats per cycle, number of requests
  outstanding; beyond that RetryAck, then PCrdGrant. A seed varies the
  latency, the answer shape and the retries, for stress; off, it is fixed and
  repeatable.
- *Storage*: the backing store file, mapped through DPI (`mem_read_line`,
  `mem_write_line` with byte enables). gem5 places the memory ranges in the
  file one after another, page-aligned, so the header (§6) carries the table
  (base, size, offset) and an address outside it is an error.

It lives in chi-hnf (`verification/cosim`), on `chi_pkg` types; without the DPI
storage it has its own array.

*Later, an RTL SN-F*: OpenNoC's `snf.v` (in chi-rnf; CHI-E to AXI4) can stand
at the same place. It needs a flit converter — 12-bit TxnID and DBID and wider
opcodes against this HN-F's 8-bit IDs — and an AXI memory, and it serves no
atomics, so it is an addition and not a replacement.

### 5.4 Checks in Questa

The HN-F's own assertions; the links' protocol assertions; `chi_snf_model`'s
checks in mode `questa`; the program's own result at the end. The final memory
image can be compared only through the home image (§5.5): lines still
dirty in the HN-F or an RN-F are not in the backing store, and which lines those
are depends on timing.

### 5.5 Functional accesses

gem5 reads and writes memory functionally — loading, syscall emulation, `m5`
ops, debugging — and Ruby answers from whichever controller holds the line.

Loading is before time starts, so it needs only the backing store: in mode
`gem5` the memory controller answers for it. In mode `questa` there is none,
and a Ruby functional access no controller claims fails, so the proxy claims
every line (`AccessPermission_Backing_Store`) and answers from its memory
port. (The generic controller it derives from panics on functional accesses;
both methods are overridden.) That much is in step 1.

During a run the line may be dirty in the HN-F cache, where gem5 cannot see
it. In stages, the same for both modes:

1. bare-metal and timing-only runs, data checked by the program itself;
2. **the home image**, in the proxy, in place of asking the RTL: every write
   of an RN-F's to the HN-F passes there, so the latest value of each line at
   the home is known. Functional reads take it ahead of the backing store. A
   functional write to a line the RTL may hold is put over what the RTL returns
   for it until an RN-F has written the line back with those bytes. No mailbox,
   and no waiting on the simulator.

The same image is a check: every CompData of a coherent read must equal it.

## 6. Choosing the mode

`chi_rtl_hnf.py --snf gem5|questa` is the only switch. gem5 creates the
segment and writes the header:

| header field | used by |
|---|---|
| `snf_mode` | Questa: which SN-F is connected |
| backing store name; ranges (base, size, offset) | `chi_snf_model` |
| RN-F node IDs | checked against the testbench's `ChildNodeIds` |
| SN-F latency, bandwidth, outstanding, seed | `chi_snf_model` |

Questa reads it after reset and before its links come up, so the two sides
cannot disagree; a `+snf=` plusarg, if given, must match or the run stops.
In step 0 the traffic driver writes it in gem5's place.

What to use each for:

| | `gem5` | `questa` |
|---|---|---|
| memory timing | gem5's DRAM models | parameters of the model |
| timing of the SN-F leg | within the quantum: each crossing is off by up to one, so a miss sees two | cycle-accurate |
| atomics at memory, odd byte enables, answer shapes, random retries | no | yes |
| meant for | system runs, gem5's memory system under the HN-F | HN-F latency and bandwidth, protocol stress, debugging |

The same program must give the same result in both modes; a single-threaded
program also the same final memory image, dirty lines included (step 4). Every
test of steps 2 to 4 runs in both, and a difference points to the SN-F leg.

## 7. Bring-up

| step | what | state |
|---|---|---|
| 0 | the simulator and `chi_vip/test/hnf_rnf_driver.cc`, RN-Fs at random in gem5's place, and the memory in mode `gem5` | done |
| 1 | gem5 proxy, RN-Fs with private L1 and L2, `TimingSimpleCPU`, the shared backing store, mode `questa` | done |
| 2 | the SN-F leg, mode `gem5` (§4.1) | done |
| 3 | 2 to 8 RN-Fs, timing and O3 cores: RISC-V `mt_*`, `ds_*`, `app_*`, `bm_*`, tiny caches too; x86 `mt_plain`. Every litmus test of 2, 3 and 4 threads (7,070 of `non-mixed-size`), on O3 cores too (`run_litmus.sh`). Ports that check themselves (`sw/include/bench.h`): 27 PolyBench/C kernels (`pb_*`), SPLASH-2 FFT, LU and RADIX (`sp_*`), NPB IS class S and EP (`npb_*`), PARSEC blackscholes and canneal (`ps_*`), 22 ASCYLIB structures (`as_*`, six of them OPTIK's) and four of Synchrobench (`sb_*`) | done, both modes. The ports on 2, 4 and 8 harts, with the larger geometry of `run_rv.sh`, timing and O3: all pass. The litmus tests on O3 cores: no outcome herd forbids. Known failures that are not the co-simulation's: `test_07_lrsc_stress` (fails on gem5's own home node), litmus C-Will02+HEAD (its witness is reachable sequentially; gem5's home sees it too), and an assertion of gem5's own home node (`CHI-cache-actions.sm:2470`) on `as_ellen`, `as_ll_copy`, `as_howley` and `sb_rotating` on 4 or 8 harts, which pass over the RTL. The runs found bugs of the tests', not the HN-F's: four of `port.py`'s in the litmus tests (undeclared ABI-named clobbers, ISA10+BIS hung; `sp`/`gp`/`tp` used as data; `forall` with `filter`; mixed-size tests built though not supported); orderings that x86 gives and the ports lacked (a CAS that was not a full barrier; `as_msqueue`'s tail and next loads); `ds_fraser` never counting a remove off the size it checks (it failed everywhere, whisper too); `syscalls.c`'s memset and memcpy, which `-O2` made call themselves (the ports now build with `-fno-tree-loop-distribute-patterns`, as riscv-tests does); and `as_drachsler` livelocking under gem5's fixed timing with ASCYLIB's TAS lock (TTAS too), its ticket lock now |
| 4 | functional accesses (§5.5), SE-mode programs (`st_io`) | done; PARSEC not |
| 5 | gem5's Ruby random tester, cacheless RN-Fs, HN-F retries, quanta, clocks, loose mode, DRAM, SN-F stress | done; found a hang of the RTL, since fixed |
| 6 | the HN-F below gem5's HN-F (`Root = 0`) | not done |

gem5 needs RISC-V's L1 data caches to send evictions (`send_evictions`), which
its standard library does not ask for with a timing core: the core's reservation
is broken by them, and without an SC can succeed after another hart's store.

Mode `questa` comes first: it has fewer parts (no SN-F leg, no mapping onto
gem5's memory controller), so the RN-F side is debugged against a memory that
can be trusted.

Step 6 has no SN-F of ours: memory is below gem5's HN-F. Two levels of home
**in RTL** — leaf `hnf_top`s under a root `hnf_top`, as `sim_tree_rand`
builds — keep both modes, the root's parent link being the one that chooses.

## 8. Risks

- **gem5 RN-F behaviour the model never produced.** The HN-F is verified
  against the Murphi model's RN-F; gem5's cache may race differently (e.g.
  CompAck timing, a WriteBack overtaken by a snoop). Expected to find bugs —
  the point of the exercise — and each becomes a model case.
- **Time.** The quantum (10 ns default) trades speed for skew; a quantum
  shorter than a snoop round trip costs a barrier per transaction.
- **IDs.** 8-bit TxnIDs per RN-F bound its outstanding requests at 256,
  ample for gem5's TBE counts.
- **gem5's CHI and x86 locked instructions.** gem5's CHI caches do not hold a
  line between the read and the write of a `lock`ed instruction, so those are
  not atomic, with gem5's own home as well. x86 runs share through plain loads,
  stores and fences only (`mt_plain`); `mt_share`, which needs atomics, is for
  a RISC-V build.
- **gem5's memory controller as an SN-F** (§4.1): its assertions are on what
  gem5's own HN-F sends; ours may reach others.

## 9. Decisions

Made:
1. TLM2 sockets: in gem5, in front of the rings (§3).
2. RN-F: gem5's normal CHI RN-F (private L1/L2) and a normal core. Not
   `UnifiedRNF`, which carries no data. The core is `TimingSimpleCPU`, or O3.
3. The SN-F in Questa: the behavioural `chi_snf_model`.

4. MakeReadUnique: no decision needed (§4).
5. ISA: x86 for bring-up, the build that exists. RISC-V for atomics, litmus and
   `ds_*`: a second gem5 build (about 5 GB).
