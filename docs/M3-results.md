# M3 results: on-card producer + 1 GB DDR3 change filter (v38), 2026-12-09

## Verdict
**Experiment PASSED at 1 % changed** (criteria from plans\on-card-producer-plan.md):

| Criterion at 1 % | Target | Result |
|---|---|---|
| Wall time, C (card deltas) vs B (full copy + CPU diff) | >= 20x | **59.1x** (0.127 s vs 7.48 s per frame) |
| Host CPU, C vs B | >= 20x | **58.5x** (0.125 s vs 7.31 s) |
| Bytes moved by C vs ideal (changed lines x 64 B) | <= 1.5x | **1.11x** (11.46 MB vs 10.35 MB) |
| Mirror byte-identical | >= 1000 frames | **1000/1000**, 10 full 1 GB readbacks, negative control OK |

Safety over all runs: fence refusals 0, ring violations 0, watchdog 0, anomalies 0, no DMA/IOMMU events in the
System log (one unrelated Tcpip ephemeral-port warning during verify).

## Crossover (results\scn2-bench2.log, 0.1 % from scn2-bench3-1permille.log)

| Changed per frame | B wall s | C wall s | Wall | CPU | Bytes vs ideal |
|---|---|---|---|---|---|
| 0.1 % | 7.475 | 0.014 | 520x | 508x | 1.12x |
| 1 % | 7.481 | 0.127 | 59.1x | 58.5x | 1.11x |
| 10 % | 7.502 | 0.738 | 10.2x | 10.2x | 1.11x |
| 30 % | 7.528 | 1.936 | 3.9x | 3.9x | 1.03x |
| 50 % | 7.545 | 2.925 | 2.6x | 2.6x | 1.01x |

C still wins at 50 %. Its cost scales with changed data; B's is a fixed 1 GB copy (~140 MB/s over PCIe Gen1 x1).
Per line sent the card uses ~71 B (64 B data + address/framing).

## Scope / honesty notes
- B copies the card's DDR3 over PCIe and diffs it. That is the right baseline when the data is produced on the card
  (the experiment's premise). It is **not** a comparison against data that already lives in host DDR5. There a CPU
  diff of 1 GB is roughly 0.05-0.1 s (estimate, not measured), about a tie with C at 1 %. To be measured in the planned
  scored benchmark tool.
- C11 runs at **20 MHz** in this image (v38\image\c20, flashed). At 40 and 33 MHz the C11 regression failed on
  hardware. Cause: real routing slower than nextpnr's model. v37 (predicted 59 MHz, run at 40) passes. v38 (predicted
  45 MHz) does not. At 20 MHz all four C11 campaigns are byte-identical. Ruled out offline:
  - RTL and gate-level netlist sims pass.
  - Constant ties on all BRAM/LUT pins correct (v38\tools\bramcheck.py, lutcheck.py).
  - No clock-domain leaks into the engine; the clock is on global routing.
- Benchmark fixes made during M3 (host only, card unchanged):
  - DMA data is byte-reversed per 32-bit word on this image, like BAR reads; scn2-host now undoes it.
  - Stale ring data from aborted runs is dropped at start (adopt_ring).
  - B and C use fresh per-run producer seeds; replaying a seed rewrites identical data and made the "ideal" count
    falsely small (first-run bytes 55x).

## Measured: same job with the data already in host DDR5 (results\ddr5-bench.txt, v38\ddr5-bench)
Host: i7-14700 (28 threads), 2x16 GB DDR5-5600. Same 1,040 MB working set, random whole-line writes with fresh data
(untimed), diff + bring mirror up to date (timed), mirror checked identical after every point. Seconds per frame:

| Changed | Card (C) | DDR5 1 thread | DDR5 28 threads |
|---|---|---|---|
| 0.1 % | 0.014 | 0.092 | 0.028 |
| 1 % | 0.127 | 0.102 | 0.027 |
| 10 % | 0.738 | 0.113 | 0.029 |
| 30 % | 1.936 | 0.148 | 0.032 |
| 50 % | 2.925 | 0.179 | 0.035 |

Full 1 GB copy in DDR5: 0.074 s (1 thread, 14 GB/s), 0.028 s (28 threads, 38 GB/s).
Reading: with the data already in DDR5, the CPU beats the card at 1 % and above. One core is 1.2x faster at 1 %;
all cores are 4.7x faster but burn up to ~0.76 CPU-seconds per frame. The card only wins at 0.1 % (6.5x vs one core,
2x vs all cores). The card's 0.125 s host CPU is mostly the host tool busy-polling the ring. With an interrupt/sleep
wait it would be near zero, which is the card's real advantage (CPU left free), not raw speed.

## Runs
- results\m3-ddrinit-c20.txt: 1 GiB BIST 0 errors.
- results\scn2-smoke2.log: smoke PASS.
- results\scn2-verify.log: verify 1000 x 1 %.
- results\scn2-bench2.log and scn2-bench3-1permille.log: benchmarks. scn2-bench.log is superseded (seed-replay bug).
- results\c20.log: C11 regression at 20 MHz. results\bisect-v37.log: v37 regression.

## Open items
- C11 back to 40 MHz in v38: needs a placement with real margin (e.g. keep the engine compact or constrain it away
  from k7ddr_sub), or accept 20 MHz.
- Scored benchmark + validation tool (DDR5-resident baseline, correctness gates, safety checks).
- Test signing off and restart (ask first), then re-enable Secure Boot.
- Keep v38 c20 in flash or roll back to v37: user's call.
