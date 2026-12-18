"""Compare PCIE_2_1 input pins (const 0 / const 1 / signal) and attributes between two netlists."""
import json,sys,glob
def load(path):
    m=json.load(open(path))["modules"]; top=[k for k,v in m.items() if v.get("attributes",{}).get("top")] or list(m)
    cs=m[top[0]]["cells"]; drv={}
    for c in cs.values():
        for p,bits in c["connections"].items():
            if c["port_directions"].get(p)=="output":
                for b in bits: drv[b]=c["type"]
    pc=[c for c in cs.values() if c["type"].startswith("PCIE_2_1")][0]
    pins={}
    for p,d in pc["port_directions"].items():
        if d!="input": continue
        v=[]
        for b in pc["connections"][p]:
            if isinstance(b,str): v.append(b)
            else: v.append({"PSEUDO_GND":"0","PSEUDO_VCC":"1","GND":"0","VCC":"1"}.get(drv.get(b),"s"))
        pins[p]="".join(v[::-1])
    return pins,pc.get("parameters",{})
a,pa=load(sys.argv[1]); b,pb=load(sys.argv[2])
print("== input pins that differ (A=%s B=%s)"%(sys.argv[1].split('/')[2],sys.argv[2].split('/')[2]))
for p in sorted(set(a)|set(b)):
    if a.get(p)!=b.get(p): print(" %-28s A=%-20s B=%s"%(p,a.get(p),b.get(p)))
print("== params that differ")
for k in sorted(set(pa)|set(pb)):
    if pa.get(k)!=pb.get(k): print(" %-36s A=%s B=%s"%(k,str(pa.get(k))[:40],str(pb.get(k))[:40]))
for p in ["TRNTCFGGNT","TRNRDSTRDY","TRNRNPOK","TRNRNPREQ","TRNTDLLPSRCRDY","CFGTRNPENDINGN","PLDIRECTEDLINKAUTON","CFGPMWAKEN","SYSRSTN","CMRSTN","CMSTICKYRSTN","DLRSTN","TLRSTN","FUNCLVLRSTN","PLRSTN"]:
    print(" %-22s A=%s B=%s"%(p,a.get(p),b.get(p)))
