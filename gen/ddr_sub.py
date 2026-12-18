#!/usr/bin/env python3
# v38 DDR3 subsystem for the Kintex-7 Base C: the proven M1 LiteDRAM SoC (K7DDRPHY 1:4 @ 80 MHz, BIST, UARTBone,
# same CSR map) plus SCN2 on a native port and the DDR side of scn2_bridge. Emitted as a plain Verilog module
# (k7ddr_sub) that the PCIe endpoint instantiates; no pins here (the endpoint's board.xdc places them).
#
# Exported ports:
#   clkin            50 MHz in for the DDR PLL (the endpoint wires its clk50 global; prepare keeps it on raw 50)
#   serial_tx/rx     UARTBone (CH340, 115200) - used once at boot for DDR3 init / calibration
#   ddram_*          DDR3 pads
#   s2_*             sys-side (40 MHz) half of scn2_bridge: register request/ack + fenced DMA burst stream
import argparse

from migen import *
from litex.gen import *
from litex.build.generic_platform import *
from litex.build.xilinx import XilinxPlatform
from litex.soc.cores.clock import S7PLL, S7IDELAYCTRL
from litex.soc.interconnect.csr import CSRStorage, CSRStatus
from litex.soc.integration.soc_core import SoCCore
from litex.soc.integration.builder import Builder

from litedram.modules import MT41K256M16
from litedram.phy import s7ddrphy

_io = [
    ("clkin", 0, Pins(1)),
    ("serial", 0, Subsignal("tx", Pins(1)), Subsignal("rx", Pins(1))),
    ("ddram", 0,
        Subsignal("a", Pins(15)), Subsignal("ba", Pins(3)),
        Subsignal("ras_n", Pins(1)), Subsignal("cas_n", Pins(1)), Subsignal("we_n", Pins(1)), Subsignal("cs_n", Pins(1)),
        Subsignal("dm", Pins(4)), Subsignal("dq", Pins(32)),
        Subsignal("dqs_p", Pins(4)), Subsignal("dqs_n", Pins(4)),
        Subsignal("clk_p", Pins(1)), Subsignal("clk_n", Pins(1)),
        Subsignal("cke", Pins(1)), Subsignal("odt", Pins(1)), Subsignal("reset_n", Pins(1)),
    ),
    ("s2", 0,
        Subsignal("sclk", Pins(1)), Subsignal("sreset", Pins(1)),
        Subsignal("req", Pins(1)), Subsignal("disarm", Pins(1)), Subsignal("we", Pins(1)), Subsignal("addr", Pins(8)), Subsignal("wdata", Pins(32)),
        Subsignal("ack", Pins(1)), Subsignal("err", Pins(1)), Subsignal("rdata", Pins(32)), Subsignal("busy", Pins(1)),
        Subsignal("dma_valid", Pins(1)), Subsignal("dma_ready", Pins(1)), Subsignal("dma_first", Pins(1)),
        Subsignal("dma_last", Pins(1)), Subsignal("dma_adr", Pins(32)), Subsignal("dma_len", Pins(10)),
        Subsignal("dma_dat", Pins(64)), Subsignal("dma_bme", Pins(1)),
        Subsignal("sys_viol", Pins(16)), Subsignal("dma_quiet", Pins(1)),
    ),
]


class Platform(XilinxPlatform):
    default_clk_name   = "clkin"
    default_clk_period = 1e9/50e6

    def __init__(self):
        XilinxPlatform.__init__(self, "xc7k325tffg676-2", _io, toolchain="openxc7")


class CRG(LiteXModule):
    def __init__(self, platform, sys_clk_freq):
        self.rst          = Signal()
        self.cd_sys       = ClockDomain()
        self.cd_sys4x     = ClockDomain()
        self.cd_sys4x_dqs = ClockDomain()
        self.cd_idelay    = ClockDomain()
        self.pll = pll = S7PLL(speedgrade=-2)
        self.comb += pll.reset.eq(self.rst)
        pll.register_clkin(platform.request("clkin"), 50e6)
        pll.create_clkout(self.cd_sys,       sys_clk_freq)
        pll.create_clkout(self.cd_sys4x,     4*sys_clk_freq)
        pll.create_clkout(self.cd_sys4x_dqs, 4*sys_clk_freq, phase=90)
        pll.create_clkout(self.cd_idelay,    200e6)
        self.idelayctrl = S7IDELAYCTRL(self.cd_idelay)


class SCN2Ctl(LiteXModule):
    """ready: written 1 by the host init tool after calibration + BIST; SCN2 refuses commands until then."""
    def __init__(self, locked):
        self.ready  = CSRStorage(1, reset=0)
        self.status = CSRStatus(8)
        self.comb += self.status.status.eq(Cat(locked, self.ready.storage))


class DDRSub(SoCCore):
    def add_buffered_bist(self):
        """M1's BIST (same CSR names, same crossbar ports 0/1) with a registered cmd stage (valid+ready piped) between
        each BIST engine and its crossbar port: cuts bankmachine -> crossbar -> cmd.ready -> BIST addr_gen.ce (v38 timing).
        wdata/rdata stay direct: the crossbar only takes write data once the (now later) command is issued."""
        from litedram.frontend.bist import LiteDRAMBISTGenerator, LiteDRAMBISTChecker
        from litedram.common import LiteDRAMNativePort
        from litex.soc.interconnect import stream
        def buffered(xp):
            p = LiteDRAMNativePort(xp.mode, xp.address_width, xp.data_width, xp.clock_domain)
            b = stream.Buffer(xp.cmd.description, pipe_valid=True, pipe_ready=True)
            self.submodules += b
            self.comb += [p.cmd.connect(b.sink), b.source.connect(xp.cmd), p.wdata.connect(xp.wdata),
                          xp.rdata.connect(p.rdata), xp.flush.eq(p.flush)]
            return p
        self.add_module(name="sdram_generator", module=LiteDRAMBISTGenerator(buffered(self.sdram.crossbar.get_port())))
        self.add_module(name="sdram_checker",   module=LiteDRAMBISTChecker(  buffered(self.sdram.crossbar.get_port())))

    def __init__(self, sys_clk_freq=80e6):
        platform = Platform()
        self.crg = CRG(platform, sys_clk_freq)
        SoCCore.__init__(self, platform, sys_clk_freq,
            cpu_type=None, integrated_rom_size=0, integrated_sram_size=0,
            with_uart=False, with_timer=False,
            ident="K7 Base C LiteDRAM v38 SCN2")
        self.add_uartbone(uart_name="serial", baudrate=115200)
        self.ddrphy = s7ddrphy.K7DDRPHY(platform.request("ddram"), memtype="DDR3", nphases=4, sys_clk_freq=sys_clk_freq)
        self.add_sdram("sdram", phy=self.ddrphy, module=MT41K256M16(sys_clk_freq, "1:4"),
            with_bist=False, with_soc_interconnect=False)
        self.add_buffered_bist()
        self.scn2ctl = SCN2Ctl(self.crg.pll.locked)

        port = self.sdram.crossbar.get_port()
        assert port.data_width == 256 and port.address_width == 25, (port.data_width, port.address_width)
        s2 = platform.request("s2")
        sel = self.sdram.dfii._control.fields.sel
        ddr_ready = Signal()
        self.sync += ddr_ready.eq(self.scn2ctl.ready.storage & sel)   # calibrated, BIST passed, hardware control
        d = {n: Signal(w, name="d_" + n) for n, w in [("wr", 1), ("rd", 1), ("addr", 8), ("wd", 32), ("wr_err", 1),
             ("rdata", 32), ("dv", 1), ("dr", 1), ("df", 1), ("dl", 1), ("da", 32), ("dlen", 10), ("dd", 64), ("bme", 1)]}
        self.specials += Instance("scn2_bridge",
            i_sclk=s2.sclk, i_sreset=s2.sreset, i_req=s2.req, i_disarm=s2.disarm, i_we=s2.we, i_addr=s2.addr, i_wdata=s2.wdata,
            o_ack=s2.ack, o_err=s2.err, o_rdata=s2.rdata, o_busy=s2.busy,
            o_dma_valid=s2.dma_valid, i_dma_ready=s2.dma_ready, o_dma_first=s2.dma_first, o_dma_last=s2.dma_last,
            o_dma_adr=s2.dma_adr, o_dma_len=s2.dma_len, o_dma_dat=s2.dma_dat, i_dma_bme=s2.dma_bme,
            o_sys_viol=s2.sys_viol, o_dma_quiet=s2.dma_quiet,
            i_dclk=ClockSignal("sys"), i_dreset=ResetSignal("sys"),
            o_d_wr=d["wr"], o_d_rd=d["rd"], o_d_addr=d["addr"], o_d_wd=d["wd"], i_d_wr_err=d["wr_err"], i_d_rdata=d["rdata"],
            i_d_dma_valid=d["dv"], o_d_dma_ready=d["dr"], i_d_dma_first=d["df"], i_d_dma_last=d["dl"],
            i_d_dma_adr=d["da"], i_d_dma_len=d["dlen"], i_d_dma_dat=d["dd"], o_d_dma_bme=d["bme"])
        self.comb += port.cmd.last.eq(1)
        self.specials += Instance("scn2",
            i_clk=ClockSignal("sys"), i_reset=ResetSignal("sys"), i_ddr_ready=ddr_ready,
            i_wr=d["wr"], i_wa=d["addr"], i_wd=d["wd"], o_wr_err=d["wr_err"], i_rd=d["rd"], i_ra=d["addr"], o_rdata=d["rdata"],
            o_p_cmd_valid=port.cmd.valid, i_p_cmd_ready=port.cmd.ready, o_p_cmd_we=port.cmd.we, o_p_cmd_addr=port.cmd.addr,
            o_p_wdata_valid=port.wdata.valid, i_p_wdata_ready=port.wdata.ready, o_p_wdata_data=port.wdata.data, o_p_wdata_we=port.wdata.we,
            i_p_rdata_valid=port.rdata.valid, o_p_rdata_ready=port.rdata.ready, i_p_rdata_data=port.rdata.data,
            o_dma_valid=d["dv"], i_dma_ready=d["dr"], o_dma_first=d["df"], o_dma_last=d["dl"],
            o_dma_adr=d["da"], o_dma_len=d["dlen"], o_dma_dat=d["dd"], i_dma_bme=d["bme"])


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--sys-clk-freq", type=float, default=80e6)
    p.add_argument("--output-dir", default="build")
    a = p.parse_args()
    soc = DDRSub(a.sys_clk_freq)
    b = Builder(soc, output_dir=a.output_dir, compile_software=False, compile_gateware=False,
                csr_csv=a.output_dir + "/csr.csv")
    b.build(run=False, build_name="k7ddr_sub")


if __name__ == "__main__":
    main()
