"""List PCIE_2_1 inputs that are routed (driven) in a FASM but have no PCIE_INT_INTERFACE delay feature.
usage: delaygap.py final.dec.fasm ref1.fasm [ref2...]"""
import sys,re,json,collections
exec(open(__file__.replace("delaygap.py","pinmap_lib.py")).read())
F=load_fasm(sys.argv[1])
exec(open(__file__.replace("delaygap.py","pcieinputs.py")).read().split("a,pa=load")[0])
SIG,_=load(sys.argv[2]); sys.argv=[sys.argv[0],sys.argv[1]]+sys.argv[3:]
def issig(pin):
    # SIG[port] is the bit string MSB-first; single-bit ports match by name
    if pin in SIG and len(SIG[pin]) == 1: return SIG[pin] == "s"
    for k, v in SIG.items():
        rest = pin[len(k):]
        if pin.startswith(k) and rest.isdigit() and int(rest) < len(v):
            return v[::-1][int(rest)] == "s"
    return False
def delays(path):
    d=collections.defaultdict(set)
    for line in open(path):
        m=re.match(r"^(PCIE_INT_INTERFACE_[LR]_X\d+Y\d+)\.(PCIE_INT_INTERFACE_IMUX(?:_L)?_OUT\d+)\.(\S+DELAY\d+)\s*$",line)
        if m: d[(m.group(1),m.group(2))].add(m.group(3))
    return d
fin=delays(sys.argv[1]); refs=[delays(r) for r in sys.argv[2:]]
pcie_tile="PCIE_BOT_X189Y167"
rows=[]
for n in [n for n in _grid if n.startswith("PCIE_") and not n.startswith("PCIE_INT") and _grid[n]["grid_x"]==_grid[pcie_tile]["grid_x"]]:
    T=json.load(open(_db+"/tile_type_%s.json"%_grid[n]["type"]))
    for p in T["pips"].values():
        if "IMUX" in p["src_wire"] and "IMUX" not in p["dst_wire"]:
            pin=re.sub(r"^PCIE_(TOP_)?","",p["dst_wire"])
            for t2,w2 in node(n,p["src_wire"]):
                mm=re.match(r"PCIE_INT_INTERFACE_IMUX(_L)?_OUT(\d+)$",w2)
                if t2.startswith("PCIE_INT_INTERFACE") and mm:
                    base=re.sub(r"_OUT(\d+)$",r"\1",w2)
                    ints=[(a,b) for a,b in node(t2,base) if a.startswith("INT_")]
                    if not ints: continue
                    driven=ints[0][1] in F.get(ints[0][0],{})
                    rows.append((pin,driven,bool(fin.get((t2,w2))),[bool(r.get((t2,w2))) for r in refs]))
c=collections.Counter((d,h) for p,d,h,_ in rows if issig(p))
print("driven&delayed",c[(True,True)],"driven&NO-delay",c[(True,False)],"undriven&delayed",c[(False,True)])
for pin,d,h,r in sorted(rows):
    if d and not h and issig(pin): print("  NO DELAY:",pin,"refs have delay:",r)
