import sys
# v38 = v37 endpoint with mcpu_scan (SCN1) replaced by SCN2 in the DDR3 subsystem (k7ddr_sub), reached through
# mailbox v38 (0x400-0x4FB) and scn2_bridge. C11 path unchanged. New top-level pads: ddram_*, serial_tx/rx.
p = sys.argv[1]; s = open(p).read()
def rep(a, b):
    global s
    assert s.count(a) == 1, a[:70]; s = s.replace(a, b)
rep("""  self.comb += self.cd_sys.clk.eq(self.clk50)""",
"""  self.comb += self.cd_sys.clk.eq(self.clk50)
  self.ddram=Record([('a',15),('ba',3),('ras_n',1),('cas_n',1),('we_n',1),('cs_n',1),('dm',4),('dq',32),('dqs_p',4),('dqs_n',4),
   ('clk_p',1),('clk_n',1),('cke',1),('odt',1),('reset_n',1)],name='ddram')
  self.serial=Record([('tx',1),('rx',1)],name='serial')""")
rep("""  self.specials += Instance('mcpu_axil_mailbox',i_clk=ClockSignal('sys'),i_reset=ResetSignal('sys'),""",
"""  s2=Record([('req',1),('disarm',1),('we',1),('addr',8),('wdata',32),('ack',1),('err',1),('rdata',32),('busy',1),('viol',16),('quiet',1)],name='s2')
  dm=self.ddram
  self.specials += Instance('k7ddr_sub',
   i_clkin=ClockSignal('sys'),   # pre-surgery this is the clk50 global; prepare v38 pins the DDR PLL to raw 50 MHz
   o_ddram_a=dm.a,o_ddram_ba=dm.ba,o_ddram_ras_n=dm.ras_n,o_ddram_cas_n=dm.cas_n,o_ddram_we_n=dm.we_n,o_ddram_cs_n=dm.cs_n,
   o_ddram_dm=dm.dm,io_ddram_dq=dm.dq,io_ddram_dqs_p=dm.dqs_p,io_ddram_dqs_n=dm.dqs_n,o_ddram_clk_p=dm.clk_p,o_ddram_clk_n=dm.clk_n,
   o_ddram_cke=dm.cke,o_ddram_odt=dm.odt,o_ddram_reset_n=dm.reset_n,
   o_serial_tx=self.serial.tx,i_serial_rx=self.serial.rx,
   i_s2_sclk=ClockSignal('sys'),i_s2_sreset=ResetSignal('sys'),
   i_s2_req=s2.req,i_s2_disarm=s2.disarm,i_s2_we=s2.we,i_s2_addr=s2.addr,i_s2_wdata=s2.wdata,o_s2_ack=s2.ack,o_s2_err=s2.err,o_s2_rdata=s2.rdata,o_s2_busy=s2.busy,
   o_s2_dma_valid=ds.valid,i_s2_dma_ready=ds.ready,o_s2_dma_first=ds.first,o_s2_dma_last=ds.last,o_s2_dma_adr=ds.adr,o_s2_dma_len=ds.len,o_s2_dma_dat=ds.dat,
   i_s2_dma_bme=self.phy._bus_master_enable.status,o_s2_sys_viol=s2.viol,o_s2_dma_quiet=s2.quiet)
  self.specials += Instance('mcpu_axil_mailbox38',i_clk=ClockSignal('sys'),i_reset=ResetSignal('sys'),""")
rep("""   o_dma_valid=ds.valid,i_dma_ready=ds.ready,o_dma_first=ds.first,o_dma_last=ds.last,o_dma_adr=ds.adr,o_dma_len=ds.len,o_dma_dat=ds.dat,
   i_dma_bme=self.phy._bus_master_enable.status)""",
"""   o_s2_req=s2.req,o_s2_disarm=s2.disarm,o_s2_we=s2.we,o_s2_addr=s2.addr,o_s2_wdata=s2.wdata,i_s2_ack=s2.ack,i_s2_err=s2.err,i_s2_rdata=s2.rdata,i_s2_busy=s2.busy,
   i_s2_sys_viol=s2.viol,i_s2_dma_quiet=s2.quiet)""")
rep("""for name in ['rst_n','clk_p','clk_n','rx_p','rx_n','tx_p','tx_n']]}""",
"""for name in ['rst_n','clk_p','clk_n','rx_p','rx_n','tx_p','tx_n']],*dut.ddram.flatten(),*dut.serial.flatten()}""")
rep("""scope='v36: board-independent endpoint wrapper, TLP/BAR/Wishbone/AXI control, multi-DWORD read completions, SCN1 fenced DMA write port; no verified pins or physical acceptance'""",
"""scope='v38: v37 endpoint; SCN1 replaced by SCN2 in the DDR3 subsystem (k7ddr_sub) via mailbox38 + scn2_bridge; DDR3 + UART pads'""")
open(p, 'w', newline='\n').write(s); print("patched v38")
