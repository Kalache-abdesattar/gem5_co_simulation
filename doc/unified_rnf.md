# UnifiedRNF: one-pass L1/L2 CHI request node

UnifiedRNF replaces each core's Ruby CHI L1I, L1D and L2 controllers with a
single object that answers the core directly. It still speaks CHI to the L3
home nodes over the Ruby network, so the L3, NoC and memory are unchanged
Ruby. It exists to make multi-core trace replays with IntervalCPU faster while
keeping Ruby's timing. Ruby's per-core L1/L2 is the reference throughout.

- Source: `gem5/src/mem/ruby/protocol/chi/unified/` (`UnifiedRNF.{hh,cc,py}`)
- CPU interface: `gem5/src/cpu/interval/fast_mem.hh` (IntervalCPU only)
- Hierarchy: `config/chi/unified_rnf_hierarchy.py`
- Replay: `gem5/configs/trace_sim/replay_chi.py --l1l2-model unified`
- Validation scripts: `hpc_workloads/unified/`
- Results: `hpc_workloads/results/unified_vs_ruby_8w16w.txt`

## Design

**One lookup per access.** A line table holds the joint L1I/L1D/L2 state of
every line the core holds, so one hash lookup decides any access. The L2 is
inclusive of both L1s. Separate tag arrays with gem5 replacement policies
(TreePLRU for the L1s, RRIP for the L2, as in the Ruby configuration) only
choose victims.

**No events on hits.** The core calls `fastMemAccess()` when it issues an
access. On a hit it gets the completion tick back at once and nothing is
scheduled. On a miss it gets `MaxTick`, and the model later calls
`fastMemDone()` with the completion tick, which may still be in the future.

**No data.** The model carries no cache-line data: replays are trace-driven,
so only timing matters. Its CHI data messages travel empty.

**CHI towards the L3.** Misses, upgrades, writebacks, evictions and snoop
responses are real CHI messages on the eight CHIGenericController buffers,
sent at the ticks Ruby's L2 would send them. The HN-F sees an ordinary RN-F.

**Resource limits as in Ruby.** These pools have Ruby's sizes and stall
accesses when full:
- L1D and L1I TBEs;
- L2 request TBEs (the MSHRs towards the L3);
- replacement TBEs;
- snoop TBEs.

**L1↔L2 links.** Ruby's L1s and L2 talk over the network, and contention there
is visible in timing. The model keeps a per-link calendar for the four
directions:
- L1D up;
- L1D down;
- L1I up;
- L1I down.

It charges each message the link's bytes per cycle (control 8 B, data beat
72 B, at 16 B per cycle).

## Timing findings that mattered

Each of the following was found by comparing against Ruby's ProtocolTrace and
stats. Each one closed a visible gap.

- **One extra cycle on every response.** gem5's PacketQueue sends responses at
  `curTick()+1` or later. A port-connected core therefore sees every Ruby
  response one core cycle after the sequencer callback.
  `IntervalCPU.fastMemRespTicks=1` reproduces this. It was the whole residual
  8–11% cycle gap.
- **Fill an L1 when its data arrives, not at access time.** Ruby picks the L1
  victim when the fill happens (`CheckCacheFill`). Filling at access time
  halved blackscholes worker L2 hits.
- **Back-invalidations.** When an L2 victim is held in an L1, it is
  back-invalidated over the links before the Evict or WriteBack. This starts
  10 cycles after the fill, or 2/4 cycles if no L1 holds a copy.
- **L1D gets Sd, never unique, on a load.** Ruby's L2 has
  `fwd_unique_on_readshared` hard-coded false. An L1 load therefore gets SC if
  the L2 line is clean, or SD if it is dirty (L2 state UD_RSD). A later store
  costs an L1→L2 CleanUnique. An Sd L1 owns the dirty data: it answers
  SnpShared and invalidating snoops with data and evicts with data.
  fluidanimate showed this: 125K CleanUniques were missing, and link messages
  were off by 8–14%.
- **Snoop timing.** A snoop costs the L2 pipeline (invalidating 8, other 5),
  the L2→L1 link, L1 processing (invalidating 3, other 6), and the L1→L2 link
  (with data if the L1 owns the line). That is about 25 cycles. Snoops are
  placed on the link calendars.
- **Link clock.** The validation configuration runs the L1/L2 routers on the
  core clock (`--l1l2-link-clock core`). The L2→L3 uplinks keep the NoC clock
  (`SimpleIntLink.use_dst_clock`). The default stays `noc`. UnifiedRNF's
  latency defaults are calibrated for `core`.
- **Stats dumps.** AbstractController registers its stats-dump callback only
  for version 0, so UnifiedRNF registers its own.

## Validation method

The reference is the same replay with Ruby's L1/L2:
`--l1l2-model ruby` vs `unified`. Everything else is shared: traces, CPU, L3,
NoC, memory and configuration. The comparison covers:
- per-core and end cycles;
- L3 request counts and mean latencies by request type;
- message counts and wait per message on the four L1↔L2 link directions, plus
  the L2 input link (Ruby router throttles vs UnifiedRNF link stats).

The validation set is multi-threaded PARSEC with 8 and 16 workers:
blackscholes, swaptions, canneal, streamcluster and fluidanimate.
- **Cores:** workers + 1 (streamcluster runs two worker groups: 2 × workers + 1).
  That gives 9, 17 and 33 cores.
- **Inputs:** tiny (simdev/simsmall).
- **Held out:** timing parameters were calibrated on 4-worker runs only, so
  these runs are held-out workloads.

### Results (2026-11-27)

| workload | cores | Ruby cycles | unified | L3 requests | worst L1↔L2 link |
|---|---|---|---|---|---|
| swaptions-8w | 9 | 19.27M | +0.0% | +0.0% | 1.8% |
| canneal-8w | 9 | 55.21M | +0.1% | +0.3% | 3.9% (L1I) |
| blackscholes-8w | 9 | 106.77M | +0.0% | −0.4% | 11.5% (L1I) |
| fluidanimate-8w | 9 | 175.72M | +0.2% | +0.1% | 1.1% |
| swaptions-16w | 17 | 11.90M | +0.1% | +0.0% | 2.8% |
| canneal-16w | 17 | 38.54M | +0.1% | +0.1% | 0.8% |
| blackscholes-16w | 17 | 84.25M | −0.0% | +0.9% | 8.4% (L1I) |
| fluidanimate-16w | 17 | 187.27M | +0.2% | −0.1% | 2.1% (L1I) |
| streamcluster-8w | 17 | 62.63M | +0.3% | +0.7% | 0.2% |
| streamcluster-16w | 33 | 42.45M | +0.3% | +1.0% | 0.5% |

- **Cycles:** within 0.3% of Ruby.
- **L3 requests:** within 1%.
- **Links:** the L1D links are within 1.3%. Larger differences appear only on
  the L1I links, where message counts are small, and they don't show in
  cycles.
- **Host time:** 2–3.5× faster than Ruby end to end. These timings were taken
  on a shared host, so they are indicative only. IntervalCPU itself is about
  84% of host time with the model (perf on canneal-4w), which bounds the
  end-to-end gain.

## Known gaps

- **Writeback timing under load.** It is not exercised by these inputs.
- **Request TBEs never fill** in these runs, so MSHR-full behaviour is
  unvalidated.
- **L1I miss counts** differ by up to 12% on blackscholes.
- **Snoop stalls on busy lines** are not modelled. None appeared in the traced
  windows.

## Running

Traces come from `hpc_workloads/hpcw.py trace <workload>` and go to
`$TRACE_ROOT` (`hpc_workloads/env.sh`). They take 1–7 GB per 8w/16w workload.

```shell
cd hpc_workloads/unified
./run.sh parsec-canneal-16w ruby          # one leg -> ../runs/unified/<wl>/<leg>/
./batch.sh parsec-canneal-16w@ruby parsec-canneal-16w@unified   # J=2 parallel
./compare.py parsec-canneal-16w           # full comparison
./compare.py --brief parsec-canneal-16w parsec-swaptions-16w
# capture, run all legs, delete the trace once all legs succeed:
LEGS="ruby unified" ./pipeline.sh parsec-canneal-16w parsec-swaptions-16w
```

Legs may carry a tag and extra `replay_chi.py` arguments
(`<model>@<tag>@<arg>,<arg>`). `compare.py --ref`/`--test` then pick which leg
directories to compare.
