"""Netlist-intended constant vs bitstream-realized value for every GTXE2_CHANNEL input pin.
usage: intent.py routed.json decoded.fasm"""
import json, sys, re, collections
sys.argv_saved = list(sys.argv)
routed, fasm = sys.argv[1], sys.argv[2]
# reuse pin->IMUX mapping logic
exec(open(__file__.replace("intent.py", "pinmap_lib.py")).read())
m = json.load(open(routed))["modules"]["top"]; cs = m["cells"]
drv = {}
for cn, c in cs.items():
    for p, bits in c["connections"].items():
        if c["port_directions"].get(p) == "output":
            for b in bits: drv[b] = c["type"]
F = load_fasm(fasm)
for cn, c in sorted(cs.items(), key=lambda kv: kv[1]["attributes"].get("NEXTPNR_BEL", "")):
    if c["type"] != "GTXE2_CHANNEL": continue
    bel = c["attributes"].get("NEXTPNR_BEL", "")
    site = bel.split("/")[0]
    chan = site_to_tile(site)
    pm = pin_to_int(chan)
    bad = []; stats = collections.Counter()
    for port, bits in c["connections"].items():
        if c["port_directions"].get(port) != "input": continue
        for i, b in enumerate(bits):
            pin = port + (str(i) if len(bits) > 1 else "")
            if pin not in pm:
                pin2 = port
                if len(bits) == 1 and pin2 in pm: pin = pin2
                else: stats["nomap"] += 1; continue
            if isinstance(b, str): want = {"0": "0", "1": "1"}.get(b, "?")
            else: want = {"PSEUDO_GND": "0", "PSEUDO_VCC": "1", "GND": "0", "VCC": "1"}.get(drv.get(b), "L")
            if want == "L": stats["logic"] += 1; continue
            got = classify(F, *pm[pin])
            gotv = {"GND": "0", "VCC": "1", "DEFAULT1": "1"}.get(got, "L")
            stats["const"] += 1
            if gotv != want: bad.append((pin, want, got, "%s.%s" % pm[pin]))
    print("== %s %s -> %s  const=%d logic=%d unmapped=%d MISMATCH=%d" % (cn[-60:], site, chan, stats["const"], stats["logic"], stats["nomap"], len(bad)))
    for x in bad: print("   %-24s netlist=%s bitstream=%-9s %s" % x)
