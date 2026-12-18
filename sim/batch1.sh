#!/bin/bash
D=$(cd "$(dirname "$0")" && pwd); R=$D/results; mkdir -p $R
S=$D/run_sim.sh
for seed in 1 2 3; do bash $S 63488 16 17 200 $seed 16 > $R/small-s$seed.txt 2>&1; echo "small seed $seed: $(tail -1 $R/small-s$seed.txt)"; done
bash $S 1048576 20 22 60 7 20 > $R/medium-s7.txt 2>&1; echo "medium 64MiB seed 7: $(tail -1 $R/medium-s7.txt)"
