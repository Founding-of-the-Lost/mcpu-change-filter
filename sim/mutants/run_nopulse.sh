#!/bin/bash
# usage: run_tb38.sh LINES LBITS AW [frames] [seed] [ring_log2]
set -e
LINES=${1:-63488}; LB=${2:-16}; AW=${3:-17}; FR=${4:-60}; SEED=${5:-1}; RL=${6:-16}
V=${VERILATOR:-/root/.apio/packages/oss-cad-suite/bin/verilator}
S=$(cd "$(dirname "$0")/../.." && pwd)   # repo root
O=${SIM_OUT:-/opt/mcpu-m2-sim}/obj38m_nopulse_${LINES}
mkdir -p $O
$V --cc --exe --build -O3 -j 8 -Wno-fatal -Wno-WIDTHTRUNC -Wno-WIDTHEXPAND -Wno-PROCASSINIT -Wno-UNUSEDSIGNAL \
   -GDATA_LINES=$LINES -GLBITS=$LB -GAW=$AW --top-module tb38_top -Mdir $O \
   -CFLAGS "-O2 -DDATA_LINES=$LINES -DAWBITS=$AW" \
   $S/sim/tb38_top.v $S/rtl/mcpu_axil_mailbox38.v $S/sim/mutants/bridge_nopulse.v $S/rtl/scn2.v $S/sim/tb38.cpp -o tb > $O/build.log 2>&1 || { tail -40 $O/build.log; exit 1; }
grep -i "%Warning" $O/build.log | grep -v "WIDTH\|UNUSED" | head -20 || true
DDR_HALF_PS=${DDR_HALF_PS:-6150} $O/tb $FR $SEED $RL
