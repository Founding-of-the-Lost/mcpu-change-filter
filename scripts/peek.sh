L=/opt/mcpu-pcie-bringup-v1/build-deps/litex/litex
grep -n "class Pins" -A 14 $L/build/generic_platform.py
grep -n "def add_uartbone" -A 14 $L/soc/integration/soc.py | head -20
grep -n "class S7PLL" -A 20 $L/soc/cores/clock/xilinx_s7.py | head -30
grep -n "def register_clkin" -A 25 $L/soc/cores/clock/common.py | head -40
