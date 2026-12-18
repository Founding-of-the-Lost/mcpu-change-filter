#!/bin/bash
# Generate the v38 DDR3 subsystem Verilog (k7ddr_sub) + CSR headers. Run in WSL as root.
set -e
S=$(cd "$(dirname "$0")/.." && pwd)
D=/opt/mcpu-pcie-bringup-v1/build-deps
L=/opt/mcpu-ddr3-deps/litedram
W=/opt/mcpu-v38/sub
export PYTHONPATH=$D/migen:$D/litex:$L
rm -rf $W; mkdir -p $W
python3 $S/gen/ddr_sub.py --output-dir $W > $W/gen.log 2>&1 || { tail -30 $W/gen.log; exit 1; }
ls $W/gateware
grep -n "^module\|readmem" $W/gateware/k7ddr_sub.v | head
echo "--- CSR map vs M1 (only lines that differ)"
diff <(grep -v ident /opt/mcpu-ddr3-v1/sys80/csr.csv) <(grep -v ident $W/csr.csv) || true
