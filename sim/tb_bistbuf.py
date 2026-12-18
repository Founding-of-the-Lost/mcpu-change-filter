#!/usr/bin/env python3
# v38: functional check of ddr_sub.DDRSub.add_buffered_bist (the exact method used in the build) against the real
# LiteDRAM core (crossbar + controller + bankmachines + refresher) and LiteDRAM's SDRAM PHY model.
# A small-geometry DDR3 module keeps the model memory tiny; the controller/crossbar/BIST logic is the same.
# Third crossbar port held idle (stands in for SCN2, port 2 in the build). Prints RESULT: PASS/FAIL.
# usage (WSL): PYTHONPATH=migen:litex:litedram python3 tb_bistbuf.py /opt/mcpu-v38/sub-bistbuf/ddr_sub.py
import sys, importlib.util
from migen import *
from litex.gen.sim import run_simulation
from litedram.modules import MT41K256M16
from litedram.phy.model import SDRAMPHYModel
from litedram.core import LiteDRAMCore
import os, litedram
sys.path.insert(0, os.path.dirname(os.path.dirname(litedram.__file__)))   # litedram's own test/ before stdlib test
from test.test_bist import GenCheckCSRDriver

# migen's simulator cannot lower write-only memory ports (dat_r None); give every port a (unused) read output
from migen.fhdl.specials import Memory
_gp = Memory.get_port
Memory.get_port = lambda self, *a, **k: _gp(self, *a, **{**k, "read_capable": True})

spec = importlib.util.spec_from_file_location("ddr_sub", sys.argv[1]); ddr_sub = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ddr_sub)

class Tiny(MT41K256M16):
    nrows = 2048         # row bits >= A10 (precharge-all)
    nbanks = 2           # 2 banks x 2048 rows x 1024 cols: small model (8-bank 128 MB model was OOM-killed in WSL)

class T(Module):
    def __init__(self):
        mod = Tiny(100e6, "1:4")
        self.submodules.phy = SDRAMPHYModel(mod, data_width=32, clk_freq=100e6)
        self.submodules.sdram = LiteDRAMCore(self.phy, mod.geom_settings, mod.timing_settings, clk_freq=100e6)
        self.sdram.dfii._control.storage.reset = 1          # hardware control (sel=1), as after init
        ddr_sub.DDRSub.add_buffered_bist(self)
        idle = self.sdram.crossbar.get_port()                # SCN2 stand-in
        self.comb += [idle.cmd.valid.eq(0), idle.wdata.valid.eq(0), idle.rdata.ready.eq(1)]
    def add_module(self, name, module):
        setattr(self.submodules, name, module); setattr(self, name, module)

fails = []
def check(what, got, want):
    print(f"{what}: errors={got} expected={want} {'ok' if got == want else 'MISMATCH'}")
    if got != want: fails.append(what)

def main(dut):
    g = GenCheckCSRDriver(dut.sdram_generator); c = GenCheckCSRDriver(dut.sdram_checker)
    for _ in range(200): yield                                # let the model/refresher settle
    W = 32                                                    # bytes per native word (256 bit)
    # 1) sequential write + read back
    yield from g.reset(); yield from g.configure(base=0x4000, length=0x4000); yield from g.run()
    yield from c.reset(); yield from c.configure(base=0x4000, length=0x4000); yield from c.run()
    check("seq 16KB", c.errors, 0)
    # 2) corrupt the tail with a shifted write: overlap words must be counted as errors
    yield from g.reset(); yield from g.configure(base=0x4000 + 0x3000, length=0x4000); yield from g.run()
    yield from c.reset(); yield from c.configure(base=0x4000, length=0x4000); yield from c.run()
    check("corrupted overlap", c.errors, 0x1000 // W)
    yield from c.reset(); yield from c.configure(base=0x7000, length=0x4000); yield from c.run()
    check("shifted region", c.errors, 0)
    # 3) exactly what ddrinit does: random DATA, sequential addresses (random register = 0b01)
    yield from g.reset(); yield from g.configure(base=0x10000, length=0x8000, end=0x18000); yield from dut.sdram_generator.random.write(0b01); yield from g.run()
    yield from c.reset(); yield from c.configure(base=0x10000, length=0x8000, end=0x18000); yield from dut.sdram_checker.random.write(0b01); yield from c.run()
    check("ddrinit mode (random data) 32KB", c.errors, 0)
    # negative control, as ddrinit does it: random data written, counter pattern expected -> must be errors
    yield from c.reset(); yield from c.configure(base=0x10000, length=0x8000, end=0x18000); yield from dut.sdram_checker.random.write(0b00); yield from c.run()
    print(f"negative control: errors={c.errors} (must be > 0)")
    if c.errors == 0: fails.append("checker blind")
    # 4) diagnostic only (not used by ddrinit): random addresses repeat inside a range the size of the test, so a later
    #    write overwrites an earlier one and the checker counts it. Compare this count with the unbuffered baseline.
    yield from g.reset(); yield from g.configure(base=0x20000, length=0x8000, end=0x28000); yield from dut.sdram_generator.random.write(0b11); yield from g.run()
    yield from c.reset(); yield from c.configure(base=0x20000, length=0x8000, end=0x28000); yield from dut.sdram_checker.random.write(0b11); yield from c.run()
    print(f"diag random addr+data: errors={c.errors} (compare with baseline; duplicates expected)")

dut = T()
run_simulation(dut, [main(dut)])
print("RESULT:", "PASS" if not fails else "FAIL " + str(fails))
