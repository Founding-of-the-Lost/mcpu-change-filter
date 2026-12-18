#!/bin/bash
# usage: run_sim.sh LINES LBITS AW [frames] [seed] [ring_log2]
set -e
LINES=${1:-63488}; LB=${2:-16}; AW=${3:-17}; FR=${4:-200}; SEED=${5:-1}; RL=${6:-16}
V=${VERILATOR:-/root/.apio/packages/oss-cad-suite/bin/verilator}
S=$(cd "$(dirname "$0")/.." && pwd)   # repo root
O=${SIM_OUT:-/opt/mcpu-m2-sim}/obj_${LINES}
mkdir -p $O
$V --cc --exe --build -O3 -j 8 -Wno-fatal -Wno-WIDTHTRUNC -Wno-WIDTHEXPAND -Wno-PROCASSINIT -Wno-UNUSEDSIGNAL \
   -GDATA_LINES=$LINES -GLBITS=$LB -GAW=$AW --top-module scn2 -Mdir $O \
   -CFLAGS "-O2 -DDATA_LINES=$LINES -DAWBITS=$AW" $S/rtl/scn2.v $S/sim/tb_scn2.cpp -o tb > $O/build.log 2>&1 || { tail -30 $O/build.log; exit 1; }
$O/tb $FR $SEED $RL
