#!/bin/bash
# v38 synthesis: same Yosys+slang hybrid flow as v37 (build.py), own sources swapped. Run in WSL as root.
set -e -o pipefail
S=$(cd "$(dirname "$0")/.." && pwd); R4=/opt/mcpu-scan-v34-src; R=/opt/mcpu-v38/src
rm -rf $R; mkdir -p $R/artifacts $R/logs $R/rtl $R/endpoint-generated
cp -r $R4/private-vendor-interfaces $R/
cp $R4/rtl/fabric_engine.v $R4/rtl/mcpu_reset_sync.v $R/rtl/
cp $S/rtl/scn2.v $S/rtl/scn2_bridge.v $S/rtl/mcpu_axil_mailbox38.v $R/rtl/
cp /opt/mcpu-v38/gen/endpoint-generated/mcpu_pcie_endpoint.v $R/endpoint-generated/
cp /opt/mcpu-v38/sub/gateware/k7ddr_sub_mem.init $R/rtl/
sed "s#\$readmemh(\"k7ddr_sub_mem.init\"#\$readmemh(\"$R/rtl/k7ddr_sub_mem.init\"#" /opt/mcpu-v38/sub/gateware/k7ddr_sub.v > $R/rtl/k7ddr_sub.v
grep -c "$R/rtl/k7ddr_sub_mem.init" $R/rtl/k7ddr_sub.v
sed -e "s#Path('/opt/mcpu-scan-v34-src')#Path('$R')#" \
    -e "s#r/'rtl/mcpu_axil_mailbox.v',r/'rtl/mcpu_scan.v',#r/'rtl/mcpu_axil_mailbox38.v',r/'rtl/scn2.v',r/'rtl/scn2_bridge.v',r/'rtl/k7ddr_sub.v',#" \
    -e "s#timeout=1200#timeout=3600#" $R4/build.py > $R/build.py
grep -c "k7ddr_sub.v" $R/build.py
cd $R && python3 build.py > logs/build-stdout.txt 2>&1 || { echo SYNTH_FAIL; tail -30 logs/endpoint-hybrid-synthesis.log; exit 1; }
python3 - <<EOF
import json
d=json.load(open('$R/artifacts/ENDPOINT-HYBRID-SYNTHESIS.json'))
o=json.load(open('/opt/mcpu-scan-v37-src/artifacts/ENDPOINT-HYBRID-SYNTHESIS.json'))
print('rc',d['returncode'],'s',round(d['seconds']))
for t in sorted(set(d.get('counts',{}))|set(o.get('counts',{}))):
    a,b=o.get('counts',{}).get(t,0),d.get('counts',{}).get(t,0)
    if a!=b: print(f'{t:14} {a:>7} -> {b:>7}')
EOF
grep -i "warning" logs/endpoint-hybrid-synthesis.log | grep -iv "replacing memory\|blackbox\|wire.*is assigned" | sort | uniq -c | sort -rn | head -15
