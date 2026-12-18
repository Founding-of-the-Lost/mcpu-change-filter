"""Prepare the C11 MCPU Gen1 x1 PCIe netlist with V15/V24's proven PCIe start-up plumbing and
JTAG observers.  Adapted from /opt/mcpu-pcie-gen1-x4-v15/tools/prepare-input.py.

Differences from V15: one lane; BAR0 and the real TRN interface are kept (V15 was a minimal
link-only endpoint); the existing clk50 BUFG (C11's clock) is reused as the 50 MHz system clock;
the four-lane observer gets lanes 1-3 tied to 0.
usage: prepare_mcpu.py OUTDIR"""
from pathlib import Path
import json, copy, re, hashlib, collections, sys

out = Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
SRC = Path('/opt/mcpu-v38/src/artifacts/endpoint-hybrid-mapped.json')
PROBE_SRC = Path('/opt/mcpu-pcie-refclk-fabric-v14/artifacts/endpoint-input.json')
RXSEG = Path('/opt/mcpu-pcie-gen1-x4-v15/artifacts/rx-probe-segmented-mapped.json')
X4P = Path('/opt/mcpu-pcie-gen1-x4-v15/artifacts/x4-probe-mapped.json')
j = json.loads(SRC.read_text()); m = j['modules']['mcpu_pcie_endpoint']; cs = m['cells']; nn = m['netnames']
# V30 SOURCE CORRECTION: the synthesized PCIe buffer RAMB36E1s use the port-B output register (DOB_REG=1)
# but REGCLKB was left unconnected, so read data never leaves the register (received TLPs vanish).
# Xilinx pcie_bram_7x / V24 clock REGCLKB from the same user clock as CLKBWRCLK.
regclk_fixed = []
for _n, _c in cs.items():
    if _c['type'].startswith('RAMB') and 'pcie_s7' in _n and int(str(_c['parameters'].get('DOB_REG', '0')), 2) == 1 and 'REGCLKB' not in _c['connections']:
        _c['connections']['REGCLKB'] = list(_c['connections']['CLKBWRCLK']); _c['port_directions']['REGCLKB'] = 'input'; regclk_fixed.append(_n)
assert len(regclk_fixed) == 8, regclk_fixed
original = copy.deepcopy(j)
bj = json.loads(PROBE_SRC.read_text()); bm = bj['modules']['mcpu_pcie_endpoint']; bc = bm['cells']

used = {x for c in cs.values() for bits in c['connections'].values() for x in bits if isinstance(x, int)} | \
       {x for n in nn.values() for x in n['bits'] if isinstance(x, int)} | \
       {x for n in m['ports'].values() for x in n['bits'] if isinstance(x, int)}
nextid = max(used) + 1
def alloc():
    global nextid
    x = nextid; nextid += 1; return x
def cell(t, conns, dirs, params=None, attrs=None):
    return {'hide_name': 0, 'type': t, 'parameters': params or {}, 'attributes': attrs or {}, 'port_directions': dirs, 'connections': conns}
def native(t, cells=None):
    cells = cs if cells is None else cells
    found = [(n, c) for n, c in cells.items() if c['type'] == t]
    assert len(found) == 1, (t, len(found))
    return found[0]
def output(c, p, width=1):
    if p not in c['connections']:
        c['connections'][p] = [alloc() for _ in range(width)]; c['port_directions'][p] = 'output'
    assert len(c['connections'][p]) == width
    return c['connections'][p]

changes = []
# 0. simulation-only $print cells
prints = []
for name, c in list(cs.items()):
    if c['type'] == '$print':
        assert not any(d == 'output' for d in c['port_directions'].values())
        prints.append(name); del cs[name]

_, ib = native('IBUFDS_GTE2'); ref = ib['connections']['O']; assert len(ref) == 1
# 1. system clock = existing clk50 BUFG (drives C11)
pad = m['ports']['clk50']['bits']
ibuf = [c for c in cs.values() if c['type'] == 'IBUF' and c['connections']['I'] == pad]; assert len(ibuf) == 1
sysin = ibuf[0]['connections']['O']
sysbuf = [(n, c) for n, c in cs.items() if c['type'] == 'BUFG' and c['connections']['I'] == sysin]; assert len(sysbuf) == 1
sys50 = sysbuf[0][1]['connections']['O']
# 2. start-up control flops off the raw/fabric reference clock -> sys50; delete reference BUFGs
startup_clocks = {ref[0]}; refbufs = []
for n, c in list(cs.items()):
    if c['type'] == 'BUFG' and c['connections']['I'] == ref:
        startup_clocks.update(c['connections']['O']); refbufs.append(n)
startup = []
for n, c in cs.items():
    for p in ['C', 'CLK']:
        if p in c['connections'] and len(c['connections'][p]) == 1 and c['connections'][p][0] in startup_clocks and c['type'].startswith(('FD', 'SRL')):
            startup.append({'cell': n, 'port': p}); c['connections'][p] = sys50.copy()
assert startup, 'No raw-reference startup control found'
for n in refbufs:
    bits = cs[n]['connections']['O']
    uses = [(cn, p) for cn, c in cs.items() if cn != n for p, v in c['connections'].items() if c['port_directions'][p] == 'input' and any(b in bits for b in v)]
    assert not uses, (n, uses); del cs[n]
changes.append({'startup_flops_moved_to_sys50': len(startup), 'reference_bufg_removed': refbufs})
# 3. integer MMCM 10/8 -> 125 MHz, fixed placements
mmname, mm = native('MMCME2_ADV')
mm['parameters']['CLKFBOUT_MULT_F'] = '10.000000'; mm['parameters']['DIVCLK_DIVIDE'] = format(1, 'b')
for p in ['CLKOUT0_DIVIDE_F', 'CLKOUT2_DIVIDE', 'CLKOUT3_DIVIDE']: mm['parameters'][p] = format(8, 'b')
mm['parameters']['CLKOUT1_DIVIDE'] = format(4, 'b'); mm['attributes']['BEL'] = 'MMCME2_ADV_X0Y4/MMCME2_ADV'
for n, bel in [('BUFG_1', 18), ('BUFG_3', 19), ('BUFG_4', 20), ('BUFG_5', 16)]:
    cs[n]['attributes']['BEL'] = f'BUFGCTRL_X0Y{bel}/BUFGCTRL'
assert cs['BUFG_5']['connections']['I'] == cs['BUFG_1']['connections']['O']
cs['BUFG_5']['connections']['I'] = mm['connections']['CLKOUT0'].copy()
# 4. GTX lane0 / COMMON reference + selector + lock-detect clock
gts = sorted([(int(re.search(r'pipe_lane\[(\d+)\]', n).group(1)), n, c) for n, c in cs.items() if c['type'] == 'GTXE2_CHANNEL'])
assert [i for i, n, c in gts] == [0]
for i, n, c in gts:
    c['attributes']['BEL'] = 'GTXE2_CHANNEL_X0Y3/GTXE2_CHANNEL'
    assert c['connections']['GTREFCLK0'] == ref and c['connections']['GTREFCLK1'] == ['0']
    c['connections']['GTREFCLK0'] = ['0']; c['connections']['GTREFCLK1'] = ref.copy()
    c['connections']['CPLLREFCLKSEL'] = ['0', '1', '0']; c['connections']['CPLLLOCKDETCLK'] = sys50.copy()
    assert int(c['parameters']['PCS_RSVD_ATTR'], 2) == 0x1cf
    c['connections']['CLKRSVD'][0] = sys50[0]
_, cm = native('GTXE2_COMMON')
assert cm['connections']['GTREFCLK0'] == ref and cm['connections']['GTREFCLK1'] == ['0'] and cm['connections']['QPLLREFCLKSEL'] == ['1', '0', '0']
cm['connections']['QPLLREFCLKSEL'] = ['0', '1', '0']; cm['connections']['GTREFCLK0'] = ['0']; cm['connections']['GTREFCLK1'] = ref.copy()
pcname, pc = native('PCIE_2_1'); pc['attributes']['BEL'] = 'PCIE_X0Y0/PCIE_2_1'
assert int(pc['parameters']['BAR0'], 2) == 0xfffff000 and int(pc['parameters']['LINK_CAP_MAX_LINK_WIDTH'], 2) == 1
functional = copy.deepcopy(j)

# 5. transplant observers (history / oob_probe / rx_probe) with semantic boundary binding
probes = {n: c for n, c in bc.items() if n.startswith(('history.', 'oob_probe.', 'rx_probe.'))}
outs = {b for c in probes.values() for p, v in c['connections'].items() if c['port_directions'][p] == 'output' for b in v if isinstance(b, int)}
ins = {b for c in probes.values() for p, v in c['connections'].items() if c['port_directions'][p] == 'input' for b in v if isinstance(b, int)}
boundary = ins - outs; mapping = {}; bindings = []
_, bgt = native('GTXE2_CHANNEL', bc); _, bpc = native('PCIE_2_1', bc); _, bmm = native('MMCME2_ADV', bc); _, bib = native('IBUFDS_GTE2', bc)
def bind(old, new, why):
    assert isinstance(new, int) or new in ['0', '1'], (old, new, why)
    if old in mapping: assert mapping[old] == new, (old, mapping[old], new, why)
    else: mapping[old] = new; bindings.append({'old_bit': old, 'new_bit': new, 'binding': why})
for tag, old, new in [('lane0 GTX', bgt, gts[0][2]), ('hard PCIe', bpc, pc), ('MMCM', bmm, mm), ('reference buffer', bib, ib)]:
    for p, v in old['connections'].items():
        if not any(isinstance(x, int) and x in boundary for x in v): continue
        if p not in new['connections']:
            assert old['port_directions'][p] == 'output', (tag, p)
            output(new, p, len(v))
        nv = new['connections'][p]; assert len(nv) == len(v), (tag, p, len(nv), len(v))
        for a, b in zip(v, nv):
            if isinstance(a, int) and a in boundary: bind(a, b, tag + '.' + p)
unresolved = []
for old in sorted(boundary - mapping.keys()):
    candidates = {}
    for name, v in bm['netnames'].items():
        if old not in v['bits'] or name not in nn or not (name.startswith('pcie_s7.') or name in ['s7pciephy_clkin_signal']): continue
        if len(v['bits']) != len(nn[name]['bits']): continue
        val = nn[name]['bits'][v['bits'].index(old)]; candidates.setdefault(str(val), []).append((val, name))
    if len(candidates) != 1:
        # the system clock: in V14 the observers used their own sys buffer
        names = [n for n, v in bm['netnames'].items() if old in v['bits']]
        if any(n in ('sys_clk', 'diag_sys') or 'sys' in n.lower() for n in names):
            bind(old, sys50[0], 'system clock alias ' + ','.join(names[:3])); continue
        unresolved.append((old, names[:6], {k: [x[1] for x in v] for k, v in candidates.items()}))
        continue
    val, name = next(iter(candidates.values()))[0]; bind(old, val, name)
assert not unresolved, unresolved
def remap(bits):
    o = []
    for b in bits:
        if isinstance(b, int):
            if b not in mapping: mapping[b] = alloc()
            o.append(mapping[b])
        else: o.append(b)
    return o
for name, c in probes.items():
    assert name not in cs; c = copy.deepcopy(c); c['connections'] = {p: remap(v) for p, v in c['connections'].items()}; cs[name] = c
for name, n in bm['netnames'].items():
    if name.startswith(('history.', 'oob_probe.', 'rx_probe.')):
        assert name not in nn; n = copy.deepcopy(n); n['bits'] = remap(n['bits']); nn[name] = n
# segmented rx counter replacement (as V15)
rxold = {name: nn['rx_probe.' + name]['bits'].copy() for name in ['sys_clk', 'pipe_clk', 'ref_clk', 'jtag_clk', 'pipe_flags', 'cpll_lost', 'config_flags']}
for name in [n for n in cs if n.startswith('rx_probe.')]: del cs[name]
for name in [n for n in nn if n.startswith('rx_probe.')]: del nn[name]
rxnew = json.loads(RXSEG.read_text())['modules']['mcpu_rx_diagnostic_probe']; rxmap = {}
for name, p in rxnew['ports'].items():
    assert len(p['bits']) == len(rxold[name]); rxmap.update(zip(p['bits'], rxold[name]))
def rxrem(bits):
    o = []
    for b in bits:
        if isinstance(b, int):
            if b not in rxmap: rxmap[b] = alloc()
            o.append(rxmap[b])
        else: o.append(b)
    return o
for name, c in rxnew['cells'].items():
    c = copy.deepcopy(c); c['connections'] = {p: rxrem(v) for p, v in c['connections'].items()}; cs['rx_probe.' + name] = c
for name, v in rxnew['netnames'].items():
    v = copy.deepcopy(v); v['bits'] = rxrem(v['bits']); nn['rx_probe.' + name] = v
# USER1 lane observer: lane0 real, lanes 1-3 tied to 0
probe = json.loads(X4P.read_text())['modules']['mcpu_x4_probe']; gt0 = gts[0][2]
lf = []; pd = []
# V28: lanes 1-3 of the observer watch the PCIe user/config interface instead of tied-off lanes.
def pout(p, i=0, width=1): return [output(pc, p, width)[i]]
def pin_(p): return [pc['connections'][p][0]]
WIDTH = {p: len(v) for p, v in pc['connections'].items()}
def po(p, i=0): return pout(p, i, WIDTH.get(p, {'TRNTDSTRDY': 4, 'TRNTBUFAV': 6, 'CFGPCIELINKSTATE': 3}.get(p, 1)))
# V29: K-symbol detectors on the PIPE lane-0 interface as seen by the PCIE_2_1 block (PIPECLK domain).
def lutinit(width, ones):
    return ''.join('1' if i in ones else '0' for i in reversed(range(1 << width)))
def kdet(data, k, value, tag):
    """1 when data byte == value and its CHARISK bit is set: LUT6 on bits 0-5, LUT4 on bits 6,7,k,lut6."""
    a_out, o = alloc(), alloc()
    cs['v29det.%s.a' % tag] = cell('LUT6', {'I%d' % i: [data[i]] for i in range(6)} | {'O': [a_out]},
        {'I%d' % i: 'input' for i in range(6)} | {'O': 'output'}, {'INIT': lutinit(6, {value & 63})})
    cs['v29det.%s.b' % tag] = cell('LUT4', {'I0': [data[6]], 'I1': [data[7]], 'I2': [k], 'I3': [a_out], 'O': [o]},
        {'I0': 'input', 'I1': 'input', 'I2': 'input', 'I3': 'input', 'O': 'output'},
        {'INIT': lutinit(4, {((value >> 6) & 1) | ((value >> 7) & 1) << 1 | 4 | 8})})
    nn['v29det.' + tag] = {'hide_name': 0, 'bits': [o], 'attributes': {}}
    return [o]
RXD = pc['connections']['PIPERX0DATA']; RXK = pc['connections']['PIPERX0CHARISK']
TXD = output(pc, 'PIPETX0DATA', 16); TXK = output(pc, 'PIPETX0CHARISK', 2)
DET = []
for side, D, K in [('rx', RXD, RXK), ('tx', TXD, TXK)]:
    for sym, v in [('stp', 0xFB), ('sdp', 0x5C), ('end', 0xFD)]:
        for half in (0, 1):
            DET.append(kdet(D[8 * half:8 * half + 8], K[half], v, '%s_%s_%s' % (side, sym, 'lo' if half == 0 else 'hi')))
OBS = [
  # lane1: received symbols + core RX/config activity
  DET[0], DET[1], DET[2], DET[3], DET[4], DET[5], po('TRNTCFGREQ'), po('TRNRSRCRDY'),
  # lane2: transmitted symbols + user TX / link
  DET[6], DET[7], DET[8], DET[9], DET[10], DET[11], pin_('TRNTSRCRDY'), po('TRNLNKUP'),
  # lane3: errors and enumeration evidence
  po('CFGDEVSTATUSCORRERRDETECTED'), po('CFGDEVSTATUSURDETECTED'), po('CFGDEVSTATUSNONFATALERRDETECTED'), po('CFGDEVSTATUSFATALERRDETECTED'),
  po('CFGCOMMANDMEMENABLE'), po('CFGMSGRECEIVED'), pin_('TRNRDSTRDY'), po('TRNTERRDROP')]
OBS = [b for x in OBS for b in x]; assert len(OBS) == 24
for lane in range(4):
    for port, w in [('TXDETECTRX', 1), ('TXELECIDLE', 1), ('PHYSTATUS', 1), ('RXVALID', 1), ('RXELECIDLE', 1), ('RXSTATUS', 3)]:
        lf += gt0['connections'][port] if lane == 0 else [OBS.pop(0) for _ in range(w)]
    pd += gt0['connections']['RXPD'] if lane == 0 else ['0', '0']
assert not OBS
common = output(pc, 'PLPHYLNKUPN') + output(pc, 'PLSELLNKRATE') + output(pc, 'PLSELLNKWIDTH', 2) + output(pc, 'PLLANEREVERSALMODE', 2) + output(pc, 'PLINITIALLINKWIDTH', 3)
CUR = [b for i in range(6) for b in po('TRNTBUFAV', i)] + po('TRNTDSTRDY', 1) + po('PLTRANSMITHOTRST') + po('CFGMGMTRDWRDONEN')
assert len(CUR) == 9
for port in ['CPLLLOCK', 'TXRESETDONE', 'RXRESETDONE']:
    for lane in range(4): common += output(gt0, port) if lane == 0 else [CUR.pop(0)]
resetbuf = next(c['connections']['O'] for c in cs.values() if c['type'] == 'IBUF' and c['connections']['I'] == m['ports']['pcie_rst_n']['bits'])
common += resetbuf + mm['connections']['LOCKED'] + ['0']; assert len(common) == 24 and len(lf) == 32 and len(pd) == 8
ports = {'sys_clk': sys50, 'pipe_clk': gt0['connections']['TXUSRCLK'], 'jtag_clk': nn['history.tck_clk']['bits'], 'lane_flags': lf, 'powerdown': pd, 'common_status': common}; pm = {}
for name, p in probe['ports'].items():
    assert len(p['bits']) == len(ports[name]); pm.update(zip(p['bits'], ports[name]))
def prem(v):
    o = []
    for b in v:
        if isinstance(b, int):
            if b not in pm: pm[b] = alloc()
            o.append(pm[b])
        else: o.append(b)
    return o
for n, c in probe['cells'].items():
    name = 'x4_probe.' + n; assert name not in cs; c = copy.deepcopy(c); c['connections'] = {p: prem(v) for p, v in c['connections'].items()}; cs[name] = c
for n, c in probe['netnames'].items():
    name = 'x4_probe.' + n; assert name not in nn; c = copy.deepcopy(c); c['bits'] = prem(c['bits']); nn[name] = c

# 6. observers must not change any functional input/parameter/attribute
fm = functional['modules']['mcpu_pcie_endpoint']['cells']
for n, c in fm.items():
    now = cs[n]; assert c['parameters'] == now['parameters'] and c['attributes'] == now['attributes'], n
    for p, v in c['connections'].items(): assert now['connections'][p] == v, (n, p)
    for p, v in now['connections'].items():
        if p not in c['connections']: assert now['port_directions'][p] == 'output', (n, p)
assert m['ports'] == functional['modules']['mcpu_pcie_endpoint']['ports']
# 7. C11 engine / mailbox / bridge cells untouched relative to the original synthesis
om = original['modules']['mcpu_pcie_endpoint']['cells']
touched = []
allowed_types = {'MMCME2_ADV', 'BUFG', 'GTXE2_CHANNEL', 'GTXE2_COMMON', 'PCIE_2_1'}
moved = {s['cell'] for s in startup}
for n, c in om.items():
    if c['type'] == '$print': continue
    if n not in cs:
        assert n in refbufs, ('removed', n); continue
    now = cs[n]
    if now['parameters'] != c['parameters'] or now['attributes'] != c['attributes'] or any(now['connections'].get(p) != v for p, v in c['connections'].items()):
        if c['type'] in allowed_types or n in moved: touched.append(n); continue
        raise AssertionError(('unexpected functional change', n, c['type']))
engine_touched = [n for n in touched if n.startswith(('fabric_engine', 'mailbox', 'mcpu_')) ]
assert not engine_touched, engine_touched
chains = sorted(int(c['parameters']['JTAG_CHAIN'], 2) for c in cs.values() if c['type'] == 'BSCANE2'); assert chains == [1, 2, 3, 4], chains
# V32: MCPU-side clock (everything on sys_clk: C11 engine, mailbox, CDC read side, start-up logic, probes)
# moves from the raw 50 MHz pin to 40 MHz from a dedicated MMCM (VCO 1000 MHz = 50 x 20, /25), released by a
# BUFGCTRL only after LOCKED.  C11 behaviour is clock-for-clock identical; wall time per clock is 25 ns.
ib = next(c for c in cs.values() if c['type'] == 'IBUF' and c['connections']['I'] == m['ports']['clk50']['bits'])
bg = [c for c in cs.values() if c['type'] == 'BUFG' and c['connections']['I'] == ib['connections']['O']]
assert len(bg) == 1, len(bg)
bg = bg[0]; sysclk = bg['connections']['O']
# MCPU (C11) clock = 1000 MHz VCO / MCPU_DIV: 25 -> 40 MHz (default), 30 -> 33.3 MHz (v38 timing fallback)
import os
MCPU_DIV = int(os.environ.get("MCPU_DIV", "25")); assert MCPU_DIV in (25, 30), MCPU_DIV
raw, fb, c40, lk = alloc(), alloc(), alloc(), alloc()
bg['connections']['O'] = [raw]
cs['v32.mmcm'] = cell('MMCME2_ADV',
    {'CLKIN1': [raw], 'CLKFBIN': [fb], 'CLKFBOUT': [fb], 'CLKOUT1': [c40], 'LOCKED': [lk], 'RST': ['0'], 'PWRDWN': ['0']},
    {'CLKIN1': 'input', 'CLKFBIN': 'input', 'CLKFBOUT': 'output', 'CLKOUT1': 'output', 'LOCKED': 'output', 'RST': 'input', 'PWRDWN': 'input'},
    {'BANDWIDTH': 'OPTIMIZED', 'CLKIN1_PERIOD': '20.000000', 'CLKFBOUT_MULT_F': '20.000000', 'DIVCLK_DIVIDE': '1',
     'CLKOUT1_DIVIDE': format(MCPU_DIV, 'b'), 'CLKOUT1_PHASE': '0', 'REF_JITTER1': '0.010000'})
cs['v32.clkbuf'] = cell('BUFGCTRL',
    {'I0': [c40], 'I1': ['0'], 'S0': ['1'], 'S1': ['0'], 'CE0': [lk], 'CE1': ['0'], 'IGNORE0': ['0'], 'IGNORE1': ['1'], 'O': sysclk},
    {'I0': 'input', 'I1': 'input', 'S0': 'input', 'S1': 'input', 'CE0': 'input', 'CE1': 'input', 'IGNORE0': 'input', 'IGNORE1': 'input', 'O': 'output'},
    {'INIT_OUT': '0', 'PRESELECT_I0': 'TRUE', 'PRESELECT_I1': 'FALSE'})
for n, b in [('v32.clk50_global', raw), ('v32.mmcm_fb', fb), ('v32.clk40_raw', c40), ('v32.mmcm_locked', lk)]:
    nn[n] = {'hide_name': 0, 'bits': [b], 'attributes': {}}
# V33: keep the PCIe side exactly as V30 on the raw 50 MHz global: GTX CLKRSVD[0] (OOB clock - its signal-detect
# filters are tuned for 50 MHz) and CPLLLOCKDETCLK, the V24 start-up flops, and all JTAG observers. Only the MCPU
# domain (C11 engine, mailbox, LitePCIe bridge/CDC read side) stays on the 40 MHz sys_clk.
keep50 = []
obs_prefix = ('history.', 'rx_probe.', 'x4_probe.', 'oob_probe.')
for _n, _c in cs.items():
    hard = _c['type'] == 'GTXE2_CHANNEL'
    if not (hard or _n.startswith(obs_prefix) or _n in moved):
        continue
    for _p, _bits in _c['connections'].items():
        if _c['port_directions'].get(_p) != 'input' or sysclk[0] not in _bits:
            continue
        if hard and _p not in ('CLKRSVD', 'CPLLLOCKDETCLK'):
            raise AssertionError(('unexpected GTX pin on sys_clk', _p))
        _c['connections'][_p] = [raw if b == sysclk[0] else b for b in _bits]; keep50.append((_n, _p))
gtx50 = sorted(p for n, p in keep50 if cs[n]['type'] == 'GTXE2_CHANNEL')
assert gtx50 == ['CLKRSVD', 'CPLLLOCKDETCLK'], gtx50
assert sum(1 for n, p in keep50 if n in moved) >= 9, [x for x in keep50 if x[0] in moved]
# V38: the DDR3 subsystem's PLL (LiteDRAM CRG, 50 -> 80/320/320/200 MHz) must run from the raw 50 MHz global, not
# from the 40 MHz MCPU clock that every other sys_clk load was just moved to. Exactly one PLLE2_ADV exists, it is the
# DDR PLL, and before this rule its CLKIN1 is on sys_clk (the endpoint wires clk50 to k7ddr_sub.clkin).
plls = [(n, c) for n, c in cs.items() if c['type'] == 'PLLE2_ADV']
assert len(plls) == 1 and plls[0][0].startswith('k7ddr_sub.'), [n for n, c in plls]
pn, pll = plls[0]
assert pll['connections']['CLKIN1'] == sysclk, (pn, pll['connections']['CLKIN1'], sysclk)
assert int(str(pll['parameters']['CLKFBOUT_MULT']), 2) == 32 and int(str(pll['parameters']['CLKOUT0_DIVIDE']), 2) == 20, pll['parameters']
pll['connections']['CLKIN1'] = [raw]
# LiteX XilinxClocking.add_reset_delay(8): eight FDCEs clocked by clkin delay the PLL reset; they belong to the PLL's
# input clock, so they move to raw 50 MHz with it.
rdly = sorted(n for n, c in cs.items() if c['type'] == 'FDCE' and n.startswith('k7ddr_sub.FDCE') and c['connections'].get('C') == sysclk)
assert len(rdly) == 8, rdly
for n in rdly:
    cs[n]['connections']['C'] = [raw]
ddr_pll = {'cell': pn, 'clkin': 'raw 50 MHz (v32.clk50_global)', 'vco_mhz': 1600, 'clkout0_mhz': 80, 'reset_delay_ffs_on_raw50': rdly}
# Structural check (cell names of mapped flops are anonymous, so check by connectivity): every clock pin of every
# LiteDRAM PHY primitive is driven by a BUFG whose input is one of the DDR PLL's outputs - never sys_clk or raw 50.
# CLKOUT2 (sys4x_dqs, 90 deg) has no loads in the K7 PHY (DQS is shifted by ODELAY): Yosys removes its BUFG, as in M1.
assert not any(pll['connections']['CLKOUT2'][0] in v for c in cs.values() for q, v in c['connections'].items() if c['port_directions'].get(q) == 'input')
pll_out = {pll['connections'][p][0] for p in ('CLKOUT0', 'CLKOUT1', 'CLKOUT3')}
ddr_bufs = {c['connections']['O'][0] for c in cs.values() if c['type'] == 'BUFG' and c['connections']['I'][0] in pll_out}
assert len(ddr_bufs) == 3, len(ddr_bufs)
# ISERDES CLKB/OCLKB take ~sys4x (LiteDRAM K7 PHY): an INV whose input is a DDR PLL clock (same as the M1 hardware build)
ddr_bufs |= {c['connections']['O'][0] for c in cs.values() if c['type'] == 'INV' and c['connections']['I'][0] in ddr_bufs}
phy_types = {'OSERDESE2': ('CLK', 'CLKDIV'), 'ISERDESE2': ('CLK', 'CLKB', 'CLKDIV', 'OCLK', 'OCLKB'),
             'IDELAYE2': ('C',), 'ODELAYE2': ('C',), 'IDELAYCTRL': ('REFCLK',)}
phy_clk_pins = 0
for n, c in cs.items():
    if c['type'] in phy_types:
        for p in phy_types[c['type']]:
            bits = c['connections'].get(p)
            if bits is None or bits[0] in ('0', '1'):
                continue
            assert bits[0] in ddr_bufs, (n, c['type'], p, 'not on a DDR PLL clock')
            phy_clk_pins += 1
assert phy_clk_pins > 300, phy_clk_pins
ddr_pll['phy_clock_pins_on_ddr_pll'] = phy_clk_pins
(out / 'input.json').write_text(json.dumps(j))
receipt = {'pass': True, 'regclkb_fixed_brams': regclk_fixed, 'kept_on_50mhz': len(keep50), 'mcpu_clock_mhz': round(1000 / MCPU_DIV, 3), 'ddr_pll': ddr_pll, 'scope': 'V38 = V37 with SCN1 replaced by SCN2 in the DDR3 subsystem (k7ddr_sub: LiteDRAM 80 MHz own PLL on raw 50 MHz, UARTBone, scn2_bridge); V36 = V35 + SCN1 fenced DMA engine on a write-only LitePCIe master port; V35 = V34 + multi-DWORD MMIO read completions and SCN1 capability bit; V34 = V33 + SCN1 change-scan block in the mailbox (0x400-0xFFF); V33 = V32 with PCIe-side clocks (GTX OOB/lock-detect, start-up, observers) back on raw 50 MHz; V32 = V30 + MCPU-side clock 40 MHz from dedicated MMCM (V30 = V29 + PCIe buffer RAM REGCLKB source correction): C11 Gen1 x1 netlist + V15/V24 PCIe start-up plumbing + JTAG observers; not timing/physical qualification',
           'source_sha256': hashlib.sha256(SRC.read_bytes()).hexdigest(), 'startup_flops_moved': len(startup), 'startup_cells': sorted(moved)[:50],
           'reference_bufg_removed': refbufs, 'touched_cells': touched, 'observer_bindings': len(bindings), 'bscan_chains': chains,
           'copied_observer_cells': len(probes), 'cell_count': len(cs), 'prints_removed': len(prints)}
(out / 'PREPARATION.json').write_text(json.dumps(receipt, indent=2))
print(json.dumps({k: v for k, v in receipt.items() if k not in ('startup_cells',)}, indent=2))
