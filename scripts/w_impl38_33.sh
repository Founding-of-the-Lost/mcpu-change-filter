#!/bin/bash
# v38 prepare -> place/route over seeds -> assemble -> audit. Run in WSL as root after synth38.sh.
# VARIANT: C11 (MCPU) clock 33.3 MHz (MMCM divide 30) instead of 40. Own work dir and image name, one seed at a time.
# usage: w_impl38_33.sh ["seed groups", default "1|2|3|4|5|6|7|8"]
set -e -o pipefail
S=$(cd "$(dirname "$0")/.." && pwd); M=/opt/mcpu-v38/impl33
export MCPU_DIV=30 IMPL=/opt/mcpu-v38/impl33 TAG=c11-v38-c33
PAIRS=${1:-"1|2|3|4|5|6|7|8"}
mkdir -p $S/image

echo "== prepare"
rm -rf $M; mkdir -p $M
cd $S/tools && python3 -I prepare_mcpu38.py $M | grep -E '"pass"|kept_on|mcpu_clock|cell_count|ddr_pll|bridge_sys|clkin' | head
cp $S/constraints/board.xdc $S/constraints/clocks.py $M/
sed -i "s/net,40.0,'MCPU sys_clk 40 MHz (v32 MMCM)')/net,33.333,'MCPU sys_clk 33.3 MHz (v32 MMCM)')/" $M/clocks.py
grep -q "net,33.333,'MCPU sys_clk 33.3 MHz" $M/clocks.py || { echo "clocks.py 33.3 MHz patch failed"; exit 3; }

B=/root/.apio/packages/openxc7/bin/nextpnr-xilinx
run() {
  s=$1; O=$M-seed$s; rm -rf $O; mkdir -p $O/routes $O/logs; cd $O
  ln -sf $M/input.json input.json; cp $M/board.xdc $M/clocks.py .
  C="--chipdb /opt/mcpu-build/xc7k325tffg676.bin --seed $s"
  $B $C --json input.json --xdc board.xdc --pre-place clocks.py --freq 125 --no-route --write routes/placed.json > logs/place.log 2>&1 || { echo "seed $s place FAIL" | tee $O/RESULT; return; }
  $B $C --json routes/placed.json --no-pack --no-place --pre-route clocks.py --write routes/routed.json --report routes/timing.json --fasm routes/endpoint.fasm > logs/route.log 2>&1 || { echo "seed $s route FAIL" | tee $O/RESULT; return; }
  python3 - $s <<'EOF' | tee $O/RESULT
import json, sys
s = sys.argv[1]
want = json.load(open('CLOCK-DOMAINS.json'))
f = json.load(open('routes/timing.json'))['fmax']
ddr = [n for n, w in want.items() if w['reason'].startswith('DDR PLL') and w['mhz'] == 80.0]
# guard band (v38 hardware lesson: a C11 path with 8% modelled margin failed on silicon)
def need(n, w): return w['mhz'] * (1.15 if w['reason'].startswith('MCPU sys_clk') else 1.025 if w['reason'].startswith('DDR PLL') and w['mhz'] == 80.0 else 1.0)
bad = {n: round(f[n]['achieved'], 1) for n in want if n in f and f[n]['achieved'] < need(n, want[n])}
miss = [n for n in ddr if n not in f]
res = {n: round(f[n]['achieved'], 1) for n in want if n in f}
print('seed', s, 'PASS' if not bad and not miss else 'FAIL ' + str(bad) + (' missing ' + str(miss) if miss else ''), res)
EOF
}
set +e; P=""
IFS='|' read -ra PS <<< "$PAIRS"
for pair in "${PS[@]}"; do
  for s in $pair; do run $s & done; wait
  for s in $pair; do grep -q " PASS " $M-seed$s/RESULT 2>/dev/null && { P=$s; break; }; done
  [ -n "$P" ] && break
done
[ -n "$P" ] || { echo "NO_SEED_PASSED"; exit 2; }
echo "using seed $P"; set -e
mkdir -p $M/routes $M/logs
cp -f $M-seed$P/routes/{placed,routed,timing}.json $M-seed$P/routes/endpoint.fasm $M/routes/
cp -f $M-seed$P/logs/*.log $M-seed$P/CLOCK-DOMAINS.json $M/logs/
echo $P > $M/SEED
export MCPU_REPO=$S; cd $S && tr -d '\r' < scripts/assemble38.sh | bash 2>&1 | tail -30
export MCPU_REPO=$S; cd $S && tr -d '\r' < scripts/audit38.sh | bash 2>&1 | tail -12
echo BUILD38_DONE
