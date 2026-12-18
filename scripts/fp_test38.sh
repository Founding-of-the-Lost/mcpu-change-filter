#!/bin/bash
# Floorplan experiment: place/route one seed of the prepared v38 netlist (/opt/mcpu-v38/impl/input.json) with
# constraints/floorplan.py run after clocks.py at pre-place. Same guard-band check as w_impl38.sh.
# usage: fp_test38.sh SEED [TAG]   env FP_X0/FP_X1/FP_Y0/FP_Y1 override the DDR box (SLICE coords)
S=$(cd "$(dirname "$0")/.." && pwd); M=/opt/mcpu-v38/impl; s=$1; O=/opt/mcpu-v38/fp${2:-}-seed$s
B=/root/.apio/packages/openxc7/bin/nextpnr-xilinx
rm -rf $O; mkdir -p $O/routes $O/logs; cd $O
ln -sf $M/input.json input.json; cp $M/board.xdc $M/clocks.py .
tr -d '\r' < $S/constraints/floorplan.py > floorplan.py
printf 'exec(open("clocks.py").read())\nexec(open("floorplan.py").read())\n' > clocks_fp.py
C="--chipdb /opt/mcpu-build/xc7k325tffg676.bin --seed $s"
$B $C --json input.json --xdc board.xdc --pre-place clocks_fp.py --freq 125 --no-route --write routes/placed.json > logs/place.log 2>&1 || { echo "seed $s place FAIL"; grep -E "ERROR|floorplan" logs/place.log | head; exit 1; }
grep "^floorplan\|floorplan {" logs/place.log | head -2
$B $C --json routes/placed.json --no-pack --no-place --pre-route clocks.py --write routes/routed.json --report routes/timing.json --fasm routes/endpoint.fasm > logs/route.log 2>&1 || { echo "seed $s route FAIL"; exit 1; }
python3 - $s <<'P' | tee RESULT
import json, sys
s = sys.argv[1]
want = json.load(open('CLOCK-DOMAINS.json')); f = json.load(open('routes/timing.json'))['fmax']
def need(n, w): return w['mhz'] * (1.15 if w['reason'].startswith('MCPU sys_clk') else 1.025 if w['reason'].startswith('DDR PLL') and w['mhz'] == 80.0 else 1.0)
bad = {n: round(f[n]['achieved'], 1) for n in want if n in f and f[n]['achieved'] < need(n, want[n])}
res = {n: round(f[n]['achieved'], 1) for n in want if n in f and n in ('from213_clk','k7ddr_sub.main_clkout_buf0','from592_clk','pclk_clk')}
print('FP seed', s, 'PASS' if not bad else 'FAIL ' + str(bad), res)
P
