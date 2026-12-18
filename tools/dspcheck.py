"""Trace every netlist-constant input pin of non-PCIe RAMB36E1 cells through the decoded FASM
(BRAM tile pips -> INT tile IMUX -> general routing) and check the routed value matches.
Also reports ZINV inversion bits vs the IS_*_INVERTED parameters.
usage: dspcheck.py routed.json decoded.fasm"""
import sys, re, json, collections
src = open(__file__.replace("dspcheck.py", "constcheck2.py")).read()
src = src[:src.index("def pins_for")]          # reuse loaders + trace()
exec(src.replace("constcheck2.py\", \"pinmap_lib.py", "dspcheck.py\", \"pinmap_lib.py"))
bf = collections.defaultdict(set)
for line in open(fasm):
    mm = re.match(r"^((?:BRAM|DSP)_[LR]_X\d+Y\d+)\.(\S+?)\s*$", line.strip())
    if mm: bf[mm.group(1)].add(mm.group(2))
_tt = {}
def ttype(tile, site=None):
    t = _grid[tile]["type"]
    if site is not None:
        SITEIDX = "X0Y%d" % [k for k in _grid[tile]["sites"] if k.startswith("DSP48")].index(site)
        t = (t, SITEIDX)
    if t not in _tt:
        T = json.load(open(_db + "/tile_type_%s.json" % (t[0] if isinstance(t, tuple) else t)))
        SITEIDX = t[1] if isinstance(t, tuple) else "X0Y0"
        back = collections.defaultdict(list)
        for p in T["pips"].values(): back[p["dst_wire"]].append(p["src_wire"])
        s = [x for x in T["sites"] if x["prefix"] == "DSP48" and x["name"] == SITEIDX][0]
        _tt[t] = (back, {k: v["wire"] for k, v in s["site_pins"].items()})
    return _tt[t]
def bram_trace(tile, wire):
    back, _ = ttype(tile, CUR_SITE); path = [wire]
    for _ in range(10):
        if re.match(r"(?:DSP|BRAM)_(IMUX\d+|CTRL\d+|FAN\w*|BYP\w*|CLK\w*)_\d$", wire) or not back.get(wire):
            break
        cands = back[wire]
        used = [s for s in cands if "%s.%s" % (wire, s) in bf[tile]]
        if len(used) == 1: wire = used[0]
        elif len(cands) == 1: wire = cands[0]
        else: return "bram-ambiguous:%s %s used=%s" % (wire, cands, used), path
        path.append(wire)
    ints = [(t, w) for t, w in node(tile, wire) if re.match(r"INT_[LR]_X", t)]
    if not ints: return "no-int:" + wire, path
    t, w = ints[0]
    mm = re.match(r"(BYP|FAN)(_L)?(\d)$", w)
    if mm and w not in F.get(t, {}):   # fixed 'always' pip BYPn <- BYP_ALTn / FANn <- FAN_ALTn
        w = "%s_ALT%s" % (mm.group(1), mm.group(3))
    return trace(t, w), path + [(t, w)]
filt = sys.argv[3] if len(sys.argv) > 3 else ""
tot = collections.Counter(); bad = []; inv = []
for cn, c in sorted(cs.items()):
    if not c["type"].startswith("DSP48") or "pcie" in cn or filt not in cn: continue
    site = c["attributes"]["NEXTPNR_BEL"].split("/")[0]
    tile = site_to_tile(site); CUR_SITE = site; _, spw = ttype(tile, site)
    for p, d in c["port_directions"].items():
        if d != "input" or p.startswith("CLK"): continue
        b = c["connections"][p][0]
        want = b if isinstance(b, str) else {"PSEUDO_GND": "0", "PSEUDO_VCC": "1"}.get(drv.get(b))
        if want not in ("0", "1"): continue
        sp = p if p in spw else ([k for k in spw if k.startswith(p)] + [None])[0]
        if sp is None: tot["nopin"] += 1; bad.append((cn, p, "no site pin")); continue
        got, path = bram_trace(tile, spw[sp]); got = got.replace("1(default)", "1")
        tot[got == want] += 1
        if got != want: bad.append((cn, p, want, got, path))
    continue
    feats = bf[tile]
    for par, z in [("IS_RSTRAMARSTRAM_INVERTED", "ZINV_RSTRAMARSTRAM"), ("IS_RSTRAMB_INVERTED", "ZINV_RSTRAMB"),
                   ("IS_RSTREGARSTREG_INVERTED", "ZINV_RSTREGARSTREG"), ("IS_RSTREGB_INVERTED", "ZINV_RSTREGB"),
                   ("IS_ENARDEN_INVERTED", "ZINV_ENARDEN"), ("IS_ENBWREN_INVERTED", "ZINV_ENBWREN")]:
        isinv = int(c["parameters"].get(par, "0"), 2) & 1
        for half in ("RAMB18_Y0", "RAMB18_Y1"):
            zset = "%s.%s" % (half, z) in feats
            if zset == bool(isinv): inv.append((cn, tile, half, par, isinv, zset))
print("pins:", dict(tot)); print("inversion mismatches:", len(inv))
for x in bad[:30]: print("BAD", x)
for x in inv[:20]: print("INV", x)
