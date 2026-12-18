"""For every GTXE2_CHANNEL / PCIE_2_1 input pin whose netlist value is a constant but whose bitstream
IMUX is fed from general routing, trace the route back to its source and evaluate the source:
GND_WIRE/VCC_WIRE, or a slice LUT output whose INIT is all-0 / all-1.
usage: constcheck2.py routed.json decoded.fasm
v2: also follows always-on BRKH_INT clock-region crossings."""
import sys, re, json, collections
exec(open(__file__.replace("constcheck2.py", "pinmap_lib.py")).read())
routed, fasm = sys.argv[1], sys.argv[2]
F = load_fasm(fasm)
allf = collections.defaultdict(list)
for line in open(fasm):
    line = line.strip()
    mm = re.match(r"^(CLB\w+_X\d+Y\d+)\.(SLICE\w+_X[01])\.(\w+)\.(INIT\[63:0\])\s*=\s*64'b([01]+)", line)
    if mm: allf[(mm.group(1), mm.group(2), mm.group(3))] = mm.group(5)
m = json.load(open(routed))["modules"]["top"]; cs = m["cells"]
drv = {}
for cn, c in cs.items():
    for p, bits in c["connections"].items():
        if c["port_directions"].get(p) == "output":
            for b in bits: drv[b] = c["type"]

# always-on BRKH_INT pass-through pips: dst -> src (from prjxray ppips_brkh_int.db)
_brkh_always = {}
for _l in open(_db + "/ppips_brkh_int.db"):
    _f = _l.split()
    if len(_f) == 2 and _f[1] == "always":
        _, _dst, _src = _f[0].split(".")
        _brkh_always[_dst] = _src
_clbsrc = {}
def clb_source(tile, wire):
    t = _grid[tile]["type"]
    if t not in _clbsrc:
        T = json.load(open(_db + "/tile_type_%s.json" % t))
        _clbsrc[t] = {p["dst_wire"]: p["src_wire"] for p in T["pips"].values()}
    return _clbsrc[t].get(wire, wire)
def lut_value(tile, wire):
    wire = clb_source(tile, wire)
    # wire like CLBLL_LL_A / CLBLM_M_B / CLBLL_L_C / CLBLM_L_D  (combinational LUT6 outputs)
    mm = re.match(r"CLBL[LM]_(LL|L|M)_([A-D])$", wire)
    if not mm: return "site:" + wire
    slot, letter = mm.groups()
    slice_ = "SLICEL_X0" if (tile.startswith("CLBLL") and slot == "LL") else "SLICEL_X1" if slot == "L" else "SLICEM_X0"
    init = allf.get((tile, slice_, letter + "LUT"))
    if init is None: return "0"           # empty LUT => constant 0
    if set(init) == {"1"}: return "1"
    if set(init) == {"0"}: return "0"
    return "LUT:" + slice_ + letter + ":" + init[:16] + "..."

def trace(tile, wire):
    seen = set()
    for _ in range(80):
        src = F.get(tile, {}).get(wire)
        if src is None: return "1(default)"
        if src == "GND_WIRE": return "0"
        if src == "VCC_WIRE": return "1"
        if src.startswith("GFAN") and F.get(tile, {}).get(src) == "GND_WIRE": return "0"
        mb = re.match(r"(FAN|BYP)_BOUNCE(\d+)$", src)
        mx = re.match(r"(FAN|BYP)_BOUNCE_[NS]\d_(\d+)$", src)
        if mx:  # neighbour's bounce wire: find the owning tile's X_BOUNCEn in the same node
            own = [(t2, w2) for t2, w2 in node(tile, src) if t2.startswith("INT_") and re.match(r"(FAN|BYP)_BOUNCE\d+$", w2)]
            if not own: return "unresolved-bounce:" + tile + "." + src
            t2, w2 = own[0]; mb = re.match(r"(FAN|BYP)_BOUNCE(\d+)$", w2); tile = t2
        if mb:  # fixed bounce: X_BOUNCEn is driven by X_ALTn in the same tile (no config bit)
            nxt = (tile, "%s_ALT%s" % (mb.group(1), mb.group(2)))
            if nxt in seen: return "loop"
            seen.add(nxt); tile, wire = nxt; continue
        nxt = None
        for t2, w2 in node(tile, src):
            if t2.startswith("INT_") and (t2, w2) != (tile, src) and w2 in F.get(t2, {}):
                nxt = (t2, w2); break
        if nxt is None:
            # v2: cross clock-region break tiles through their always-on pass-through pips (no config bits)
            for t2, w2 in node(tile, src):
                if t2.startswith("BRKH_INT") and w2 in _brkh_always:
                    for t3, w3 in node(t2, _brkh_always[w2]):
                        if t3.startswith("INT_") and w3 in F.get(t3, {}):
                            nxt = (t3, w3); break
                if nxt: break
        if nxt is None:
            if src in F.get(tile, {}): nxt = (tile, src)
            else:
                # site output: find CLB wire in the node
                for t2, w2 in node(tile, src):
                    if t2.startswith("CLB"): return lut_value(t2, w2)
                return "unresolved:" + tile + "." + src
        if nxt in seen: return "loop"
        seen.add(nxt); tile, wire = nxt
    return "deep"

def pins_for(celltype):
    out = {}
    if celltype == "GTXE2_CHANNEL":
        c = [x for x in cs.values() if x["type"] == "GTXE2_CHANNEL"][0]
        chan = site_to_tile(c["attributes"]["NEXTPNR_BEL"].split("/")[0])
        return c, pin_to_int(chan)
    pc = [x for x in cs.values() if x["type"].startswith("PCIE_2_1")][0]
    pcie_tile = "PCIE_BOT_X189Y167"
    pts = [n for n in _grid if n.startswith("PCIE_") and not n.startswith("PCIE_INT") and _grid[n]["grid_x"] == _grid[pcie_tile]["grid_x"]]
    for n in pts:
        T = json.load(open(_db + "/tile_type_%s.json" % _grid[n]["type"]))
        for p in T["pips"].values():
            if "IMUX" in p["src_wire"] and "IMUX" not in p["dst_wire"]:
                pin = re.sub(r"^PCIE_(TOP_)?", "", p["dst_wire"])
                for t2, w2 in node(n, p["src_wire"]):
                    mm = re.match(r"PCIE_INT_INTERFACE_IMUX(_L)?_OUT(\d+)$", w2)
                    if t2.startswith("PCIE_INT_INTERFACE") and mm:
                        base = re.sub(r"_OUT(\d+)$", r"\1", w2)
                        ints = [(a, b) for a, b in node(t2, base) if a.startswith("INT_")]
                        if ints: out[pin] = ints[0]
    return pc, out

total = collections.Counter(); bad = []
for ct in ["GTXE2_CHANNEL", "PCIE_2_1"]:
    c, pm = pins_for(ct)
    for p, d in sorted(c["port_directions"].items()):
        if d != "input": continue
        bits = c["connections"][p]
        for i, b in enumerate(bits):
            pin = p if len(bits) == 1 else p + str(i)
            if pin not in pm and p in pm and len(bits) == 1: pin = p
            if pin not in pm: continue
            want = b if isinstance(b, str) else {"PSEUDO_GND": "0", "PSEUDO_VCC": "1"}.get(drv.get(b), None)
            if want not in ("0", "1"): continue
            got = trace(*pm[pin]).replace("1(default)", "1")
            total[(ct, got == want)] += 1
            if got != want: bad.append((ct, pin, want, got))
print({"%s %s" % (k[0], "OK" if k[1] else "BAD"): v for k, v in total.items()})
for x in bad[:40]: print("  BAD", x)
