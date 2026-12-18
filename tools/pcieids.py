"""Intended vs bitstream-realized constant values on PCIE_2_1 ID input pins.
usage: pcieids.py routed.json decoded.fasm"""
import sys, re, json, collections
exec(open(__file__.replace("pcieids.py", "pinmap_lib.py")).read())
routed, fasm = sys.argv[1], sys.argv[2]
m = json.load(open(routed))["modules"]["top"]; cs = m["cells"]
drv = {}
for cn, c in cs.items():
    for p, bits in c["connections"].items():
        if c["port_directions"].get(p) == "output":
            for b in bits: drv[b] = c["type"]
pc = [c for c in cs.values() if c["type"].startswith("PCIE_2_1")][0]
F = load_fasm(fasm)
pcie_tile = "PCIE_BOT_X189Y167"
pts = [n for n in _grid if n.startswith("PCIE_") and not n.startswith("PCIE_INT") and _grid[n]["grid_x"] == _grid[pcie_tile]["grid_x"]]
pin2int = {}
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
                    if ints: pin2int[pin] = ints[0]
import os
ports = sorted({re.sub(r"\d+$", "", p) for p, d in pc["port_directions"].items() if d == "input"}) if os.environ.get("ALLPINS") else ["CFGVENDID", "CFGDEVID", "CFGREVID", "CFGSUBSYSVENDID", "CFGSUBSYSID"]
summary = collections.Counter()
for port in ports:
    bits = pc["connections"].get(port)
    if bits is None:
        n = 0
        while ("%s%d" % (port, n)) in pc["connections"]: n += 1
        if n == 0: print(port, "not connected in netlist"); continue
        bits = [pc["connections"]["%s%d" % (port, i)][0] for i in range(n)]
    want = []; got = []; miss = 0
    for i, b in enumerate(bits):
        w = b if isinstance(b, str) else {"PSEUDO_GND": "0", "PSEUDO_VCC": "1", "GND": "0", "VCC": "1"}.get(drv.get(b), "L")
        want.append(w)
        key = "%s%d" % (port, i)
        if key not in pin2int: got.append("?"); miss += 1; continue
        c = classify(F, *pin2int[key])
        got.append({"GND": "0", "VCC": "1", "DEFAULT1": "1"}.get(c, "L"))
    W = "".join(reversed(want)); G = "".join(reversed(got))
    hx = lambda s: hex(int(s, 2)) if set(s) <= {"0", "1"} else s
    ok = all(w == g or w == "L" or g == "?" for w, g in zip(W, G))
    summary["ok" if ok else "bad"] += 1
    if not ok or not os.environ.get("ALLPINS"):
        print("%-24s netlist=%-12s bitstream=%-12s %s" % (port, W, G, "OK" if ok else "MISMATCH"))
print(dict(summary))
