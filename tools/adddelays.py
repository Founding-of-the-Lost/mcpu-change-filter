"""Emit PCIE_INT_INTERFACE delay features (as used by the Vivado references) for inputs the
candidate actually drives.  usage: adddelays.py cand.fasm out_delays.fasm ref1.fasm [ref2.fasm...]"""
import sys, re
exec(open(__file__.replace("adddelays.py", "pinmap_lib.py")).read())
cand, out, refs = sys.argv[1], sys.argv[2], sys.argv[3:]
F = load_fasm(cand)
want = set()
for r in refs:
    for line in open(r):
        m = re.match(r"^(PCIE_INT_INTERFACE_[LR]_X\d+Y\d+)\.(PCIE_INT_INTERFACE_IMUX(?:_L)?_OUT(\d+))\.(PCIE_INT_INTERFACE_IMUX(?:_L)?_DELAY\d+)\s*$", line)
        if m: want.add((m.group(1), m.group(2), m.group(4)))
lines = []; skipped = 0
for t, o, d in sorted(want):
    base = re.sub(r"_OUT(\d+)$", r"\1", o)
    ints = [(t2, w2) for t2, w2 in node(t, base) if t2.startswith("INT_")]
    if ints and ints[0][1] in F.get(ints[0][0], {}):
        lines.append("%s.%s.%s" % (t, o, d))
    else:
        skipped += 1
open(out, "w").write("\n".join(lines) + "\n")
print("reference delay features: %d ; applied (input driven by candidate): %d ; skipped (unused): %d" % (len(want), len(lines), skipped))
