# mcpu-change-filter

A hardware "change filter" on an FPGA card. The card holds about 1 GB of data in its own DDR3 memory, and the PC
keeps a copy (a mirror) of it. Instead of the PC copying all 1 GB and searching it for changes, the card keeps
track of which 64-byte lines were written and sends only those. The PC copy stays byte-identical.

This is the "v38" / "SCN2" experiment of the MCPU hobby project: a Kintex-7 card (XC7K325T "Base C") with a
PCIe Gen1 x1 endpoint, built with the open toolchain (Yosys, nextpnr-xilinx, prjxray).

How it works, technically:
- An on-card **producer** (a synthetic workload: xorshift32 addresses, tunable count and clumping) writes 64-byte
  lines into a 992 MiB data region in DDR3 (LiteDRAM, 80 MHz controller clock).
- Each write also marks one byte in a **dirty bytemap** in DDR3 (byte-masked write, no read-modify-write). An
  on-chip **summary** (one bit per 32 lines, 62 KiB of block RAM) says which bytemap words are non-zero.
- A **sync** walks only the marked groups and streams `{mask, group}` headers plus the dirty lines into a
  **DMA ring** in PC memory. It clears the marks as it goes. The ring is owned by the Windows driver and fenced in
  hardware: the card can write only inside it, and only while the driver has armed it.
- The host tool (`host-scn2`, Rust) reads the ring, applies the lines to its 1 GiB mirror and returns credit.

## Status

| Part | State |
|---|---|
| SCN2 + producer, alone (Verilator, DDR3 + DMA + host models, up to full 992 MiB size) | passes in simulation (M2) |
| Mailbox + clock-crossing bridge + SCN2 with two clocks (tb38), disarm and dead-DDR-clock tests, mutants | passes in simulation |
| DDR3 on the card (1 GiB BIST, 0 errors) | **verified on hardware** (see [k7-ddr3](https://github.com/Founding-of-the-Lost/k7-ddr3)) |
| Full v38 image on the card: correctness, 1000 frames at 1 %, benchmarks | **verified on hardware** (M3, 2026-12-09) |
| C11 engine (other part of the same image) at 40 MHz | **fails** on hardware in v38; this image runs it at 20 MHz |

The experiment **passed** its pre-registered criteria (written down in
[docs/on-card-producer-plan.md](docs/on-card-producer-plan.md) before building).

## Results (hardware, 2026-12-09)

Mode B = copy all 1 GB over PCIe each frame, then a CPU diff. Mode C = the card sends only changed lines.

| Criterion at 1 % of lines changed | Target | Result |
|---|---|---|
| Wall time, C vs B | >= 20x less | **59.1x** (0.127 s vs 7.48 s per frame) |
| Host CPU time, C vs B | >= 20x less | **58.5x** (0.125 s vs 7.31 s) |
| Bytes moved by C vs ideal (changed lines x 64 B) | <= 1.5x | **1.11x** (11.46 MB vs 10.35 MB) |
| Mirror byte-identical | >= 1000 frames | **1000/1000**, 10 full 1 GB readbacks, negative control OK |

| Changed per frame | B wall (s) | C wall (s) | Wall ratio | CPU ratio | Bytes vs ideal |
|---|---|---|---|---|---|
| 0.1 % | 7.475 | 0.014 | 520x | 508x | 1.12x |
| 1 % | 7.481 | 0.127 | 59.1x | 58.5x | 1.11x |
| 10 % | 7.502 | 0.738 | 10.2x | 10.2x | 1.11x |
| 30 % | 7.528 | 1.936 | 3.9x | 3.9x | 1.03x |
| 50 % | 7.545 | 2.925 | 2.6x | 2.6x | 1.01x |

Safety over all runs: 0 fence refusals, 0 ring violations, 0 watchdog events, 0 anomalies, no DMA/IOMMU events in
the Windows System log.

### Read these numbers with the caveats

- **B is slow mostly because the link is slow.** PCIe Gen1 x1 moves about 141 MB/s, so copying 1 GB takes about
  7.5 s. The large ratios come from that. The bytes-moved figure (1.11x of ideal) does not depend on the link.
- **If the data already lives in PC memory, the CPU wins.** `ddr5-bench` does the same job (same 1,040 MB working set,
  same random whole-line writes) entirely in host DDR5 on an i7-14700 with 2x16 GB DDR5-5600:

  | Changed | Card (C) | DDR5, 1 thread | DDR5, 28 threads |
  |---|---|---|---|
  | 0.1 % | 0.014 s | 0.092 s | 0.028 s |
  | 1 % | 0.127 s | 0.102 s | 0.027 s |
  | 10 % | 0.738 s | 0.113 s | 0.029 s |
  | 50 % | 2.925 s | 0.179 s | 0.035 s |

  The card only wins at 0.1 %. Its real advantage is that the PC's CPU stays free (the 0.125 s of host CPU in C is
  mostly the tool busy-polling the ring). The CPU baseline was measured at 14 GB/s on 1 thread and 38 GB/s on 28 threads, so it is
  not a weak baseline.
- **CPUs already track their own writes.** MMU dirty bits, Linux soft-dirty and userfaultfd tell software which
  pages the CPU wrote. A card like this mainly helps for changes made by devices or by logic on the card (the
  premise of this experiment), not for data the CPU writes itself.
- **Synthetic producer.** The writer is a random-address generator, not a real application.
- **C11 at 20 MHz.** The image also carries the project's C11 engine. At 40 and 33 MHz its regression failed on
  hardware (real routing slower than nextpnr's timing model); at 20 MHz all four C11 campaigns are byte-identical.
- **Known bug (fixed in the host code):** producer register `0x08` counts the **total lines per frame**, not clumps.
  With clumps (`run` > 1) the host must pass `lines = clumps x run`. The published M3 numbers used `run = 1`, so they
  are not affected.
- One board, one PC, one day of runs.

Full details: [docs/M3-results.md](docs/M3-results.md). Desk prediction before building: [docs/m0-results.md](docs/m0-results.md).
Simulation report: [docs/M2-simulation.md](docs/M2-simulation.md).

## Hardware needed

> **Before flashing:** writing the SPI flash erases the image the board shipped with. Read it back and keep a copy first (Vivado hardware manager: `readback_hw_cfgmem`). These pins and settings are for the XC7K325T "Base C" board only; on another board they can drive pins the wrong way.

- Kintex-7 Base C board (XC7K325T-2FFG676, 1 GiB DDR3) in a PCIe slot, plus its USB-C UART (CH340) for DDR3 init.
- A JTAG cable (programming the flash; Vivado's hardware manager is used only for that).
- Windows 11 PC with test signing on (the driver is test-signed), Administrator rights, and a full power cycle after
  flashing (this card enumerates from flash only after a cold boot).
- About 3 GB of free RAM for the host tool (mirror + check buffer).

## Build

The bitstream build is **not self-contained**. It is the v37 image from
[k7-pcie-endpoint](https://github.com/Founding-of-the-Lost/k7-pcie-endpoint) with the 256 KB scan engine (SCN1) replaced by SCN2
and the DDR3 subsystem. From that repo it needs:
- the endpoint generator (`gen/generate-endpoint.py` and helpers), which `gen/patch_gen38.py` patches;
- the C11 engine RTL (`rtl/fabric_engine.v`, `rtl/mcpu_reset_sync.v`) and the hybrid synthesis script;
- the selector-fix / IBUF-normalize tools and the Vivado reference FASM used by `tools/adddelays.py`.

Same caveat as the endpoint: synthesis, place and route and bitstream generation are open source, but the PCIe
wrapper (`pcie_7x`) is generated locally by AMD Vivado's free IP generator, like every LitePCIe 7-series design.
Those files are never committed; the endpoint repo has the recipe.

The scripts still use the author's `/opt/...` locations. Order (WSL/Linux, as root):

```sh
scripts/gen_sub.sh        # LiteX: DDR3 subsystem k7ddr_sub.v (LiteDRAM + BIST + UARTBone + SCN2 hookup)
scripts/gen_ep.sh         # endpoint top, patched by gen/patch_gen38.py to instantiate k7ddr_sub + mailbox38
scripts/synth38.sh        # Yosys (+slang) synthesis
scripts/w_impl38.sh       # prepare, nextpnr over seeds, assemble (VREF patch, PCIe delays, fast boot), audits
```

Host side (Windows target):

```sh
cd host-scn2  && cargo build --release      # scn2-host.exe (library + CLI)
cd ddr5-bench && cargo build --release      # CPU-only baseline
driver/build.sh                             # mcpubar.sys + mcpupcie.exe with mingw-w64 (test-signed use only)
```

Simulation (Verilator):

```sh
sim/run_sim.sh 63488 16 17 200 1 16         # SCN2 alone: lines, LBITS, AW, frames, seed, ring log2
sim/run_tb38.sh 2048 11 13 60 4 14          # mailbox38 + bridge + SCN2, two clocks (16 KiB ring)
sim/mutants/run_nofence.sh                  # mutant controls: each must FAIL
```

## Run (hardware, Windows, as Administrator)

Follow [docs/M3-runbook.md](docs/M3-runbook.md). In short:
1. Flash the image (`flash/mkmcs.tcl`, `flash/program-v38-6m.tcl`; edit the cable serial first), cold boot.
2. Install the test-signed `mcpubar.sys` (the INF opts the device into IOMMU DMA remapping).
3. `ddrinit.exe COMn 1024 fast` (from [k7-ddr3](https://github.com/Founding-of-the-Lost/k7-ddr3), built against this image's
   headers) - calibrates DDR3, runs the 1 GiB BIST and only then sets SCN2 "ready".
4. `scn2-host info`, `scn2-host smoke`, `scn2-host verify 1000 10 100`, `scn2-host bench 10 3 20`.

The flashed image's SHA-256 is in `flash/SHA256SUMS`. Bitstreams are not stored here.

## Layout

```
rtl/            scn2.v (filter + producer + ring DMA), scn2_bridge.v (80 MHz DDR <-> 40 MHz sys crossing),
                mcpu_axil_mailbox38.v (BAR0 register window, watchdog, disarm pulse)
gen/            ddr_sub.py (LiteX DDR3 subsystem with SCN2), patch_gen38.py (endpoint generator patch)
constraints/    board.xdc (PCIe, DDR3, UART pins), clocks.py, floorplan.py (nextpnr pre-place scripts)
scripts/        build steps (generate, synth, place/route, assemble, audit)
tools/          bitstream audit tools (constant ties, PCIe IDs, BRAM/LUT pins), fast-boot patch, prepare step
sim/            Verilator testbenches, run scripts, mutants/, results/
driver/         v38 variant of the Windows driver (ring DMA) and its test client
host-scn2/      Rust library + CLI: card access, ring reader, mirror, verify/bench
ddr5-bench/     Rust CPU-only baseline (same job in host DDR5)
flash/          JTAG/flash Tcl scripts, image checksum
docs/           plan, M0 model + results, M2 simulation, M3 runbook + results
results/        M3 hardware logs (ddrinit, smoke, verify, bench, C11 regressions), build summaries
```

`results/*-replies.jsonl` are C11 campaign replies used for the byte-identical regression checks.

## Related repos

- [k7-ddr3](https://github.com/Founding-of-the-Lost/k7-ddr3): the DDR3 bring-up this builds on (LiteDRAM memtest, `ddrinit` tool).
- [k7-pcie-endpoint](https://github.com/Founding-of-the-Lost/k7-pcie-endpoint): the open-toolchain PCIe endpoint base (x1 verified, x4 built).
- [k7-pcie-driver](https://github.com/Founding-of-the-Lost/k7-pcie-driver): the Windows test-signed driver; `driver/` here is its v38 ring-DMA variant.
- [mcpu-lab](https://github.com/Founding-of-the-Lost/mcpu-lab): Windows GUI that validates the card and runs visual demos; uses `host-scn2`.
- [mcpu-pcie-bringup-log](https://github.com/Founding-of-the-Lost/mcpu-pcie-bringup-log), [mcpu-fabric-experiments](https://github.com/Founding-of-the-Lost/mcpu-fabric-experiments): earlier stages.
- [mcpu-notes](https://github.com/Founding-of-the-Lost/mcpu-notes): project hub (idea, retrospective, reviews).

License: MIT, see `LICENSE`. Copyright (c) 2026 Founding-of-the-Lost. Third-party parts keep their own licenses: files adapted from LiteX/LitePCIe/LiteDRAM keep their BSD-2-Clause notices, and anything derived from the UCI handwritten-digits dataset stays under CC BY 4.0 with its attribution. No AMD/Xilinx files are included.
