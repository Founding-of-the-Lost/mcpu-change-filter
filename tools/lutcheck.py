"""Trace netlist-constant LUT/LUTRAM input pins (A1..A6, WA*) of cells matching a name filter
through the decoded FASM and compare with the wanted constant. usage: lutcheck.py routed.json fasm [filter]"""
import sys, re, json, collections
src = open(__file__.replace("lutcheck.py", "constcheck2.py")).read()
src = src[:src.index("def pins_for")]
exec(src.replace('"constcheck2.py", "pinmap_lib.py"', '"lutcheck.py", "pinmap_lib.py"'))
filt = sys.argv[3] if len(sys.argv) > 3 else "fabric_engine"
_sp = {}
def sitepins(tile, site):
    t = _grid[tile]["type"]
    if t not in _sp:
        T = json.load(open(_db + "/tile_type_%s.json" % t))
        _sp[t] = T["sites"]
    sites = _grid[tile]["sites"]; stype = sites[site]
    # match by position: tile_type sites are listed in the same order as tilegrid sites
    idx = list(sites).index(site)
    return {k: v["wire"] for k, v in _sp[t][idx]["site_pins"].items()}
_s2t = {}
for n, t in _grid.items():
    for s in t.get("sites", {}): _s2t[s] = n
tot = collections.Counter(); bad = []
for cn, c in cs.items():
    if filt not in cn or not c["type"].startswith("SLICE_LUT"): continue
    site, bel = c["attributes"]["NEXTPNR_BEL"].split("/")
    tile = _s2t[site]; spw = sitepins(tile, site); letter = bel[0]
    for p, bits in c["connections"].items():
        if c["port_directions"].get(p) != "input": continue
        if not bits: continue
        b = bits[0]
        want = b if isinstance(b, str) else {"PSEUDO_GND": "0", "PSEUDO_VCC": "1"}.get(drv.get(b))
        if want not in ("0", "1"): continue
        mm = re.match(r"(W?A)(\d)$", p)
        if not mm: continue
        sp = (letter + mm.group(2)) if mm.group(1) == "A" else ("%sX" % letter if False else None)
        if p.startswith("WA"):
            tot["WA-skip"] += 1; continue      # WA pins share the A-pin IMUXes (checked via A)
        w0 = spw[sp]
        ints = [(t, w) for t, w in node(tile, w0) if re.match(r"INT_[LR]_X", t)]
        if not ints:
            w0 = clb_source(tile, w0)
            ints = [(t, w) for t, w in node(tile, w0) if re.match(r"INT_[LR]_X", t)]
        got = trace(*ints[0]).replace("1(default)", "1")
        tot[(p, got == want)] += 1
        if got != want: bad.append((cn, bel, p, want, got))
print(dict(tot))
for x in bad[:25]: print("BAD", x)
