#!/bin/bash
# Post-route: selector repair (if needed) -> IBUF flag normalize -> PCIe input delays -> assemble -> audits -> fastboot
set -e
S=${MCPU_REPO:?set MCPU_REPO to the repo root}
O=${IMPL:-/opt/mcpu-v38/impl}; cd $O; mkdir -p asm
B=/root/.apio/packages/openxc7/bin; DB=/opt/mcpu-toolchain-source/prjxray-db/kintex7; PART=$DB/xc7k325tffg676-1/part.yaml
W=/opt/mcpu-vivado-ref-diff
# 0) v38 DDR3: nextpnr-xilinx 0eae9fbb writes the SSTL135 internal VREF (0.675 V) for SSTL input banks; SSTL15 needs 0.75 V (as M1)
sed 's/\.VREF\.V_675_MV$/.VREF.V_750_MV/' routes/endpoint.fasm > asm/vref.fasm
echo "VREF features: $(grep 'VREF\.V_' asm/vref.fasm | sed 's/.*\.VREF\.//' | sort | uniq -c | tr '\n' ' ')"
! grep -q 'VREF\.V_675_MV' asm/vref.fasm || { echo "VREF 675 left"; exit 1; }
F=asm/vref.fasm
# 1) selector: are lane0 CPLLREFCLKSEL pins routed in the legacy FASM?
if grep -q '^GTX_CHANNEL_3_X219Y202\.GTXE2_CHANNEL_CPLLREFCLKSEL0\.' $F; then echo "selector already routed"; cp $F asm/a.fasm
else
  for w in IMUX15 IMUX14 IMUX11; do ! grep -qE "^INT_R_X89Y191\.$w\." $F || { echo "SELECTOR MUX CONFLICT $w"; exit 1; }; done
  cat $F /opt/mcpu-pcie-mcpu-gen1-x1-selfix-v4/selector-fix.fasm > asm/a.fasm; echo "selector fix appended"
fi
# 2) IBUFDS_GTE2 IN_USE normalize (guarded tool from V24)
python3 -I /opt/mcpu-pcie-gen1-x4-v24-selector-fix/tools/normalize-ibuf-fabric-flag.py --prepack input.json --routed routes/routed.json \
  --legacy-fasm asm/a.fasm --output asm/b.fasm --report asm/IBUF-NORMALIZE.json --part xc7k325tffg676-1 || { echo "normalize refused (see message) - continuing without"; cp asm/a.fasm asm/b.fasm; }
# 3) decode a first assembly to find which PCIe inputs are driven, then add delays
$B/fasm2frames --db-root $DB --part xc7k325tffg676-1 asm/b.fasm asm/b.frames
$B/xc7frames2bit --part_file $PART --part_name xc7k325tffg676-2 --frm_file asm/b.frames --output_file asm/b.bit
$B/bitread --part_file $PART -o asm/b.bits -z -y asm/b.bit >/dev/null
$B/tabbypy3 $W/b2f.py $DB xc7k325tffg676-1 asm/b.bits | sort > asm/b.dec.fasm
python3 -I $S/tools/adddelays.py asm/b.dec.fasm asm/delays.fasm $W/vend.fasm $W/ref.fasm
cat asm/b.fasm asm/delays.fasm > asm/final.fasm
$B/fasm2frames --db-root $DB --part xc7k325tffg676-1 asm/final.fasm asm/final.frames
$B/xc7frames2bit --part_file $PART --part_name xc7k325tffg676-2 --frm_file asm/final.frames --output_file asm/c11-v38.bit
$B/bitread --part_file $PART -o asm/final.bits -z -y asm/c11-v38.bit >/dev/null
$B/tabbypy3 $W/b2f.py $DB xc7k325tffg676-1 asm/final.bits | sort > asm/final.dec.fasm
echo "delay features in final: $(grep -c _DELAY asm/final.dec.fasm)"
echo "VREF in final (decoded): $(grep 'VREF' asm/final.dec.fasm | sed 's/.*\.VREF\.//' | sort | uniq -c | tr '\n' ' ')"
# 4) audits
echo "== GTX pin intent"; python3 -I $S/tools/intent.py routes/routed.json asm/final.dec.fasm
echo "== PCIe pin intent"; ALLPINS=1 python3 -I $S/tools/pcieids.py routes/routed.json asm/final.dec.fasm | tail -n 25
echo "== IDs"; python3 -I $S/tools/pcieids.py routes/routed.json asm/final.dec.fasm
echo "== IBUFDS IN_USE present?"; grep -c 'IBUFDS_GTE2_Y1.IN_USE' asm/final.dec.fasm || true
# 5) fast boot
python3 -I $S/tools/fastboot.py asm/c11-v38.bit asm/c11-v38-fast.bit
cp asm/c11-v38-fast.bit $S/image/${TAG:-c11-v38}-fast.bit; sha256sum asm/c11-v38-fast.bit
