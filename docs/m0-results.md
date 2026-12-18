# M0 results: desk prediction for the 1 GB experiment (2026-12-08)

Model: `m0_model.py`. Its inputs are either measured on this PC and card, or labelled as assumptions.

## Prediction at the approved criterion point (1% of 64-byte lines changed, Gen1 x1 link)
| | B: full copy + CPU diff | C: card deltas | Ratio | Criterion |
|---|---|---|---|---|
| Wall time per frame | 12.6 s | 0.135 s | **~94x** | ≥20x: pass |
| Host CPU per frame | 90 ms | 3.4 ms | **~26x** | ≥20x: pass, little margin |
| Bytes vs ideal | — | 1.07x (whole lines change) / 8.5x (one word per line) | — | ≤1.5x: **depends on the producer** |

- At 0.1% changed: ~900x wall and ~260x CPU.
- At 10%: 9x wall and 2.6x CPU.
- At 50%: 1.9x wall, and C uses *more* CPU than B (0.5x).
- Wall-time crossover: ~94% of lines changed.
- On a faster link (Gen2 x4, estimated), all wall times shrink about 16x but the ratios stay the same. The win is in bytes moved, not in our slow link.

## What this means for the design
1. **Granularity matters more than anything else.** Change tracking must be at 64-byte lines to stay near ideal.
   At 1 KB blocks, scattered writes would move 16x+ more bytes than ideal.
2. **On-chip memory is too small for one dirty bit per line.** 1 GB has 16.8M lines, and 16.8M bits is 2 MB, which is all of
   the chip's block RAM. Plan: a two-level tracker.
   - A 32 KB on-chip summary holds one bit per 4 KB page.
   - The 2 MB line bitmap lives in DDR3, with a small write-combining cache in front.
   - The card walks dirty pages, reads their line bits, and sends only dirty lines.
3. **The host CPU win depends on the per-line apply cost,** which is assumed at 15 ns. If it's 2x worse, the 1% CPU ratio drops to ~13x
   (fail). Mitigation: send runs of consecutive dirty lines as one record, and batch the list. **M2 must measure this
   early on the PC alone**, which needs no hardware.
4. **The "≤1.5x ideal bytes" criterion should state the producer's write pattern.**
   - With whole-line updates (typical for structs, pixels, simulation cells), it passes.
   - With one isolated word per line, line granularity alone can't reach it.
   - I'll report both patterns rather than pick the flattering one.

## Unchanged risks
- **M1:** can the open-source flow drive the DDR3 (LiteDRAM)? A feasibility check is running.
- **DDR3 bandwidth on the card:** the producer, the tracker's DDR3 updates and the delta readout all share DDR3-800 x32
  (~3.2 GB/s peak, ~2 GB/s realistic). That is far above the link rate, so it's not expected to limit C.

## Update: per-line apply cost measured (same day)
`MCPU-work\m2\apply_bench.rs` applies sorted random dirty lines (64 B each, from a separate payload buffer) to a 1 GiB mirror
on this PC. It costs **7.8-13 ns per line**: 0.17 ms at 0.1%, **1.3 ms at 1%**, 21 ms at 10%, 57 ms at 50%.
At 1% the host CPU ratio vs B is therefore **~69x**, not the 26x the model assumed. The CPU criterion now has a large margin.
At 50%, C (57 ms) is still slightly cheaper than B (90 ms).
