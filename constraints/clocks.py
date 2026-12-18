import json
clocks={}
def add(net,mhz,why):
 if net is None:return
 name=str(net.name)
 if name in clocks:
  if clocks[name]['mhz']!=mhz:raise RuntimeError('Conflicting clock '+name+' '+why)
 else:clocks[name]={'mhz':mhz,'reason':why};ctx.addClock(name,mhz)
ddr_pll=None
for item in ctx.cells:
 name=str(item.first);c=item.second
 if str(c.type)=='GTXE2_CHANNEL':
  for p,f in [('CPLLLOCKDETCLK',50.0),('DRPCLK',125.0),('TXUSRCLK',125.0),('RXUSRCLK',125.0),('TXOUTCLK',100.0)]:add(c.ports[p].net,f,name+'.'+p)
 if str(c.type).startswith('PCIE_2_1'):
  for p in ['USERCLK','USERCLK2','PIPECLK']:add(c.ports[p].net,125.0,name+'.'+p)
 if str(c.type).startswith('MMCME2_ADV') and name=='MMCME2_ADV':add(c.ports['CLKIN1'].net,100.0,'PCIe MMCM input')
 if name=='v32.mmcm':add(c.ports['CLKIN1'].net,50.0,'MCPU MMCM input (raw 50 MHz)')
 if str(c.type).startswith('PLLE2_ADV'):
  if ddr_pll is not None:raise RuntimeError('more than one PLLE2_ADV')
  ddr_pll=(name,c)
for n,f in [('history.tck_buf',50.0),('oob_probe.source_buf',100.0),('rx_probe.ref_buf',50.0)]:add(ctx.cells[n].ports['O'].net,f,n)
for n in ['from558_clk','clk125_clk']:
 if n in ctx.nets:add(ctx.nets[n],125.0,n)
add(ctx.cells['v32.clkbuf'].ports['O'].net,40.0,'MCPU sys_clk 40 MHz (v32 MMCM)')
# v38 DDR3 subsystem: PLL on raw 50 MHz; CLKOUT0 sys 80, CLKOUT1 sys4x 320, CLKOUT3 idelay 200 (CLKOUT2 sys4x_dqs unused)
if ddr_pll is None:raise RuntimeError('no DDR PLL')
pn,pc=ddr_pll
add(pc.ports['CLKIN1'].net,50.0,pn+'.CLKIN1 (raw 50 MHz)')
outs={str(pc.ports['CLKOUT%d'%k].net.name):f for k,f in [(0,80.0),(1,320.0),(3,200.0)] if pc.ports['CLKOUT%d'%k].net is not None}   # CLKOUT2 (sys4x_dqs) unused by the K7 PHY
seen=0
for item in ctx.cells:
 name=str(item.first);c=item.second
 if str(c.type) in ('BUFG','BUFGCTRL') and c.ports['I' if str(c.type)=='BUFG' else 'I0'].net is not None:
  i=str(c.ports['I' if str(c.type)=='BUFG' else 'I0'].net.name)
  if i in outs:add(c.ports['O'].net,outs[i],'DDR PLL '+i+' via '+name);seen+=1
if seen!=3:raise RuntimeError('DDR PLL outputs buffered: %d'%seen)
with open('CLOCK-DOMAINS.json','w')as out:json.dump(clocks,out,indent=2)
print('C11 PCIe + DDR clocks',len(clocks))
