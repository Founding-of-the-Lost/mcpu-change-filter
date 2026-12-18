# v38 / M3 hardware session runbook (draft, nothing run yet)

Image: `v38\image\c11-v38-fast.bit` = v37 (C11 + PCIe Gen1 x1) with SCN1 replaced by SCN2 + 1 GB DDR3 subsystem.
Each step needs an explicit OK; save your work before steps 1, 3 and 4.

## 0. Preconditions (no hardware)
- Build passed timing on a seed, audits clean (intent / constcheck / delaygap), VREF patched to 750 mV.
- tb38 (mailbox38 + bridge + SCN2, two clocks) PASS incl. disarm, dead-DDR-clock, and mutant controls.
- `ddrinit38.exe`, `mcpubar.sys` (v38), `scn2-host.exe` built.

## 1. SRAM check of the DDR3 subsystem (JTAG, no flash write, no driver)
`ddr3\run-ddr3-test.ps1 -Bit v38\image\c11-v38-fast.bit -Exe ddrinit38.exe -MiB 1024 -Mode fast`
- disables the PCI device, loads v38 into SRAM, runs fast calibration (M1 values) + BIST over 1 GiB,
  then reloads v37 from flash. Falls back to full leveling (25 min) if the fast BIST fails.
- Pass = 0 BIST errors, `scn2ctl ready=1`. Also tells us the M1 calibration carries over to the new placement.
- Needs a PC restart afterwards for the v37 endpoint to come back (as in M1).

## 2. Flash v38 (JTAG, flash write)
`vivado -mode batch -source v38\image\mkmcs.tcl` then `program-v38-6m.tcl` (erase + program + verify).
Rollback: `v37\image\program-v37-6m.tcl` (v37 .mcs kept) - original vendor flash backups untouched.

## 3. Test signing on + v38 driver (asks first; needs restart)
- `bcdedit /set testsigning on` (you approve), install v38 `mcpubar.sys` (test-signed).
- Full power-off / power-on (PCIe enumerates from flash only after a cold boot).
- Driver arms the SCN2 ring (largest of 4 MiB .. 64 KiB it can allocate below 4 GB).

## 4. Bring-up + correctness
1. `ddrinit38.exe COM18 1024 fast`  (UART; sets scn2ctl ready after a clean BIST)
2. `scn2-host info`                  (ring, fence, ddr_ready)
   + Device Manager / `Get-PnpDeviceProperty ... DEVPKEY_Device_DmaRemappingPolicy` = 2 (IOMMU remapping opted in via INF)
3. C11 regression: existing v37 host campaign replay must stay byte-identical.
4. `scn2-host smoke`                 (fence cross-check card vs driver, DMA-free frame, delta syncs of 1/10/100 lines;
   refusal/violation counters must not move). Then check the System event log for DMA/IOMMU faults. Stop on any surprise.
5. `scn2-host verify 1000 10 100`    (1000 frames at 1%, FULL readback every 100 frames + negative control)

## 5. Benchmarks (criteria fixed in plans\on-card-producer-plan.md)
`scn2-host bench 10 3 20` (1%), then 1, 100, 300, 500 permille for the crossover.
Win at 1%: C >= 20x less wall and host CPU than B, C bytes <= 1.5x ideal, mirror byte-identical over >= 1000 frames.

## Afterwards
- Test signing off (asks first) + restart; remind: re-enable Secure Boot.
- Keep v38 in flash or roll back to v37 - your call.
