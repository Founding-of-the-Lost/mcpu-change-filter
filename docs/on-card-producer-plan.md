# Plan: on-card producer + change filter (draft for approval, 2026-12-08)

## The question
Data is produced **on the card**, and the PC keeps a live mirror of it. Does a generic hardware change filter on
the card's memory write port keep that mirror current for much less PC work and link traffic than the
alternatives? The producer must not need to be modified.

Why this setting: in every earlier test the PC wrote the data itself, so software could track changes for free.
Here only the card sees the writes, so the comparison is fair.

## Setup
- **Memory:** the board's 1 GB DDR3 (2x MT41K256M16, 32-bit), driven by LiteDRAM (open source, BSD).
  The pinout comes from the vendor UCF in `Manuals\Kintex` (read only, not published).
- **Producer (on card):** a synthetic writer with tunable change rate and locality, which plays the role of our
  `k` parameter. We may also add one "real" workload, such as a cellular automaton, for credibility.
  The C11 engine stays in the image, and its replays must remain byte-identical.
- **Change filter:** a dirty bitmap per 1 KB block (1M blocks, 128 KB of BRAM), set on every DDR3 write
  whose value actually changes. This is the existing SCN1 idea, scaled up.
- **Transport:** the existing fenced DMA. The card writes into one driver-owned ring buffer (a few MB),
  and the host copies chunks into its 1 GB mirror. The safety model is unchanged:
  - one fenced buffer;
  - only the driver can arm DMA;
  - simulation first;
  - you save your work before live runs.

## What we compare (same link, same frames)
| Mode | What happens | Host work |
|---|---|---|
| A. Full copy | card DMAs all 1 GB each frame | copy-out |
| B. Full copy + CPU diff | A, then the CPU finds what changed | copy-out + ~90 ms diff |
| C. Card deltas | card DMAs only the dirty blocks plus a list | copy-out of the deltas only |
| Ideal | bytes actually changed (the lower bound) | — |

We report **bytes moved** and **host CPU time** as well as wall time, so the result doesn't depend on our slow
Gen1 x1 link (~90 MB/s measured). On a faster link, A gets faster, but the bytes ratio stays the same.

## Win criteria (fixed now, before building)
- **Win**, at 1% of blocks changed per frame:
  - C uses **≥20x less wall time and ≥20x less host CPU time than B**;
  - C moves at most 1.5x the ideal number of bytes;
  - the mirror is byte-identical to card memory (full readback check) over ≥1000 frames.

  Expected: A is ~11 s per frame and C is ~0.1 s.
- **Also reported:** the crossover change rate where C stops winning (expected around 30-50%).
- **Negative result:** if C wins by less than 5x at 1%, we write that up plainly.

## Milestones (each one gated)
- **M0 (desk, no hardware).** Extend the Rust model to predict A/B/C at 0.1/1/10/50% change, and review it with you.
- **M1 (biggest risk).** DDR3 on the open flow, standalone: LiteDRAM K7 PHY plus a memory test, read over JTAG.
  - I found no public report of LiteDRAM DDR3 built with nextpnr-xilinx. The PHY needs
    ISERDES/OSERDES/IDELAY, and openXC7 support for these is unproven on our board.
  - **Gate:** memtest passes over all of 1 GB.
  - **If it stalls after a few attempts, you decide:**
    - (a) use Vivado for this experiment only (private, and the publishing rule still holds);
    - (b) shrink to on-chip memory (~2 MB, which is too small to be convincing);
    - (c) stop.
- **M2 (simulation).** Producer + dirty bitmap + DDR3 + DMA in simulation, using the existing testbench style plus a
  LiteDRAM model. Check against the Rust model.
- **M3 (hardware).** Correctness first, then A/B/C benchmarks, all batched into one restart per image.

## What I need from you
- Approval of the criteria above (or edits to them).
- Confirmation that the existing DMA approval covers this. It's the same card and the same safeguards;
  only the ring-buffer size grows, to at most a few MB.
- The M1 fallback choice, only if M1 stalls.
