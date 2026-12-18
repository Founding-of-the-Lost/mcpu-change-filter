#!/bin/bash
# Generate the v38 PCIe endpoint top (mcpu_pcie_endpoint.v). Run in WSL as root.
set -e
S=$(cd "$(dirname "$0")/.." && pwd)
G6=/opt/mcpu-pcie-c11-v36-gen; G=/opt/mcpu-v38/gen
rm -rf $G; mkdir -p $G/artifacts
cp $G6/generate-endpoint.py $G6/gen1_phy.py $G6/stable_comb_emitter.py $G6/mcpu_wishbone_control.py $G/
cp $G6/artifacts/BUILD-DEPENDENCY-REVISIONS.json $G/artifacts/
ln -sfn /opt/mcpu-pcie-mcpu-gen1-x1-v1/build-deps $G/build-deps
python3 $S/gen/patch_gen38.py $G/generate-endpoint.py
cd $G && python3 generate-endpoint.py 2>&1 | tail -2
V=$G/endpoint-generated/mcpu_pcie_endpoint.v
sed -n '/^module mcpu_pcie_endpoint/,/^);/p' $V
grep -n "k7ddr_sub\|mcpu_axil_mailbox38\|mcpu_scan" $V | head
