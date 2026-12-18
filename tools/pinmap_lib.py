import json, re, collections
_db = "/opt/mcpu-toolchain-source/prjxray-db/kintex7"
_grid = json.load(open(_db + "/xc7k325t/tilegrid.json"))
_conn = json.load(open(_db + "/xc7k325t/tileconn.json"))
_bypos = {(t["grid_x"], t["grid_y"]): (n, t["type"]) for n, t in _grid.items()}
_rules = collections.defaultdict(list)
for _r in _conn:
    _a, _b = _r["tile_types"]; _dx, _dy = _r["grid_deltas"]
    for _wa, _wb in _r["wire_pairs"]:
        _rules[(_a, _wa)].append((_dx, _dy, _b, _wb)); _rules[(_b, _wb)].append((-_dx, -_dy, _a, _wa))
def node(tile, wire):
    seen = set(); todo = [(tile, wire)]
    while todo:
        t, w = todo.pop()
        if (t, w) in seen: continue
        seen.add((t, w)); g = _grid[t]
        for dx, dy, tb, wb in _rules[(g["type"], w)]:
            n = _bypos.get((g["grid_x"] + dx, g["grid_y"] + dy))
            if n and n[1] == tb: todo.append((n[0], wb))
    return seen
def site_to_tile(site):
    for n, t in _grid.items():
        if site in t.get("sites", {}): return n
def pin_to_int(chan):
    tt = json.load(open(_db + "/tile_type_%s.json" % _grid[chan]["type"]))
    out = {}
    for p in tt["pips"].values():
        dst, src = p["dst_wire"], p["src_wire"]
        if dst.startswith("GTXE2_CHANNEL_") and re.match(r"GTXE2_IMUX\d+_\d+$", src):
            nd = node(chan, src); ints = [(t, w) for t, w in nd if t.startswith("INT_")]
            if not ints:
                for t, w in nd:
                    mm = re.match(r"GTXE2_INT_INTERFACE_IMUX_OUT(\d+)$", w)
                    if t.startswith("GTX_INT_INTERFACE") and mm:
                        ints = [(t2, w2) for t2, w2 in node(t, "GTXE2_INT_INTERFACE_IMUX" + mm.group(1)) if t2.startswith("INT_")]
            if ints: out[dst[len("GTXE2_CHANNEL_"):]] = ints[0]
    return out
def load_fasm(path):
    feats = collections.defaultdict(dict)
    for line in open(path):
        mm = re.match(r"^(INT_[LR]_X\d+Y\d+)\.([A-Z0-9_]+)\.([A-Z0-9_]+)\s*$", line)
        if mm: feats[mm.group(1)][mm.group(2)] = mm.group(3)
    return feats
def classify(F, inttile, imux):
    src = F.get(inttile, {}).get(imux)
    if src is None: return "DEFAULT1"
    if src == "VCC_WIRE": return "VCC"
    if src.startswith("GFAN"):
        return "GND" if F.get(inttile, {}).get(src) == "GND_WIRE" else "GFAN?"
    return "LOGIC"
