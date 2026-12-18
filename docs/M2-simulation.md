# M2: SCN2 change filter for the 1 GB DDR3 buffer, simulation (2026-12-08)

## Design (rtl/scn2.v)
- **Tracked data:** 992 MiB (16,252,928 lines of 64 B) at the start of DDR3. It is written only by the on-card producer.
- **Dirty bytemap in DDR3:** one byte per line (15.5 MiB), right after the data. A mark is one byte-masked write
  of 0xFF, with no read-modify-write. Marks that fall in the same 32-byte map word are combined into one write.
- **On-chip summary:** one bit per map word (32 lines = 2 KiB of data), 62 KiB of block RAM. A sync visits only the
  map words whose bit is set, so an empty sync takes about 8k clocks instead of a 15.5 MiB scan.
- **Sync output** (8-byte little-endian beats):
  - header `{mask32, group32}`, then one 64 B line per set mask bit, lowest bit first.
  - DELTA sends only dirty groups. It clears each map word and summary bit as it goes.
  - FULL sends every group with mask 0xFFFFFFFF and leaves the tracking state alone.
  - END `{ops, 0xFFFFFFFF}` closes every sync.
- **Ring DMA** (`scn2_ring`):
  - The host ring is 4 KiB to 16 MiB, with a status word `{ops, wp}` just past it. The fence is `[base, base+size+4 KiB)`.
  - Bursts are at most 128 B, never cross 128 B (so never 4 KiB), and always carry an even number of DWORDs, so the v37 odd-TLP wedge
    cannot happen.
  - Status is written every 4 KiB, before waiting for credit, and at the end of each sync. The host returns
    credit through the read-pointer register.
  - Same safety contract as SCN1:
    - DMA works only when armed and with bus mastering on;
    - disarming is accepted at any time;
    - a burst not yet started is dropped and counted.
- **Producer** (synthetic stand-in for the real on-card workload):
  - writes per frame, a run length (locality) and xorshift32 addresses;
  - whole-line writes, or one 8-byte word per line.
- **Not yet in it:**
  - "only if the value changed" compare mode: needs a read before every write, which halves producer bandwidth;
  - next-group prefetch (see performance);
  - clock-domain crossing to the PCIe clock (integration step).

## Verification (sim/tb_scn2.cpp, Verilator)
- **DDR3 model:** in-order execution, random command/write-data stalls, 8-32 clock read latency, random power-up contents
  (including the bytemap; INIT clears it).
- **PCIe DMA model:** random `ready`. Every burst is checked for:
  - armed state;
  - fence;
  - length 2..32 DW, even;
  - 128 B boundary;
  - 8 B alignment;
  - beat count.
- **Host model:** polls the status word while the sync runs, parses records into a mirror, and returns credit. The ring is
  64 KiB to 4 MiB, so it wraps and stalls on credit all the time.
- **After every sync:**
  - the mirror matches card memory byte for byte (whole data region);
  - the bytemap is all zero;
  - lines sent = distinct lines written;
  - END op number is correct;
  - no anomalies.
- **Negative controls:**
  - a deliberately flipped mirror byte is caught;
  - a sync without DMA armed is rejected;
  - bad ring configs are rejected.
- **Safety test:** DMA is disarmed mid-sync. Bursts are dropped and counted, the sync still finishes, and re-arming plus a FULL sync recovers.

| Run | Size | Frames | Result |
|---|---|---|---|
| small seeds 1/2/3 | 3.9 MiB | 200 each | PASS (2.7 M lines checked) |
| medium seed 7 | 64 MiB | 60 | PASS (2.97 M lines) |
| perf seed 11 | 64 MiB | 25 | PASS |
| full size seed 21 | 992 MiB | initial FULL + 4 (1% each) | PASS: 1.04 GB FULL copy + 647k delta lines, 0 violations |

## Performance (no random stalls, about 20-clock average DDR read latency in the model)
| 1% of lines per frame | Engine | Ring bytes per line | Bytes vs ideal (dense) |
|---|---|---|---|
| scattered (run 1) | 59 clocks per line | 70.9 | 1.11x |
| clustered (run 256) | 18.5 clocks per line | 64.3 | 1.004x |
| FULL | 17.3 clocks per line | 64.1 | — |

At 80 MHz and full size, 1% scattered is about 162k lines, so the engine needs about 120 ms. The Gen1 x1 link needs about 135 ms for the
same 11.5 MB. Through the ring the two overlap, so the link stays the bottleneck, matching M0's prediction for C
(0.135 s). A faster link would make the engine the limit. The fix is to prefetch the next group's map word while the
current group's lines stream (the per-group round trip is about 40 of the 59 clocks).

## Next (integration, M3 prep)
1. Put SCN2 and LiteDRAM into the v37 PCIe image. This needs a clock-domain crossing (DDR3 at 80 MHz, PCIe user clock at 125 MHz) for
   the register bus and the DMA stream, and a larger BAR0 or a register window for SCN2.
2. DDR3 init on the integrated image: keep UARTBone for bring-up. Add a fast `ddrinit` mode that loads the
   M1 delays directly, so init takes seconds rather than 25 minutes.
3. Host app: ring consumer plus 1 GiB mirror (Rust), the A/B/C benchmark modes, and the full readback check over 1000 frames.

## Integration sim (tb38): mailbox38 -> scn2_bridge -> scn2, two clocks
Top `sim/tb38_top.v`, TB `sim/tb38.cpp`, run `sim/run_tb38.sh LINES LBITS AW frames seed ring_log2` (env `DDR_HALF_PS` sets the DDR clock).
Registers go through real AXI-Lite handshakes at 40 MHz; DDR model and SCN2 at ~81.3 MHz (non-integer ratio).
Extra checks over tb_scn2: C11 ID 0x000 unchanged; 0x500 read / 0x4FC write / misaligned write -> SLVERR; commands
rejected before ddr_ready; ring change rejected while armed; mid-sync disarm every 13th frame -> no burst may *start*
after the disarm write's B response, 0x4FC must report quiet, then re-arm + FULL resync is byte-exact.

| run | result |
|---|---|
| 2048 lines, seeds 1-6, rings 4/16/64 KiB | PASS |
| 63488 lines, seed 7, 64 KiB ring, 4 disarms | PASS |
| 2048 lines, seed 8, DDR at 23 MHz (slower than sys) | PASS |
| mutant: sys fence ignores en_s | caught ("new burst after disarm completed") |
| mutant: gate does not wait for whole burst | caught at DDR 23 MHz ("gap inside a burst"); not reachable at 81 MHz |

### Host-safety additions (after the first tb38 pass)
- **Bridge watchdog (mailbox38):** an SCN2 access not acknowledged within 1024 sys clocks (25.6 us) completes with
  SLVERR / 0xFFFFFFFF and marks the bridge dead; while dead+busy SCN2 accesses fail at once, C11 is never blocked;
  0x4FC = {quiet, dead, 6'd0, timeouts[7:0], refused[15:0]}. Reason: a PCIe read must never wait on a stopped DDR clock.
- **Direct disarm pulse:** any write of 0 to 0x448 closes the sys-side fence (`en_s`) in the same cycle, even when
  the bridge is dead and the write itself is refused; a late acknowledge of an earlier arm cannot re-arm (`dis_since`).

| run | result |
|---|---|
| DDR clock stopped before arming: read fails after 1027 sys clocks, C11 OK, recovers | PASS |
| DDR clock stopped mid-sync (frames 17, 34): read times out, disarm, clock back -> no new burst | PASS (seeds 10, 11, 12 @63488) |
| mutant: bridge ignores the disarm pulse | caught on seed 11 ("new burst after disarm completed"); seed 10 not (needs a partial burst in the FIFO when the clock stops) |
