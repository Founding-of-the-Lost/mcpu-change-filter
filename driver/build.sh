#!/bin/bash
# Cross-build the Windows kernel driver and the user-mode client with mingw-w64 (Linux/WSL).
# The driver is test-signed only: load it with Windows test signing on (bcdedit /set testsigning on).
set -e
cd "$(dirname "$0")"; mkdir -p out
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Werror -std=gnu11 \
  -I/usr/share/mingw-w64/include/ddk -D_AMD64_ -DNTDDI_VERSION=0x0A000000 \
  -fno-stack-protector -fno-builtin -mno-stack-arg-probe -fno-asynchronous-unwind-tables \
  -nostdlib -shared -Wl,--subsystem,native -Wl,--entry,DriverEntry \
  -Wl,--image-base,0x140000000 -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va \
  -Wl,--file-alignment,0x1000 -Wl,--section-alignment,0x1000 \
  -o out/mcpubar.sys mcpubar.c -lntoskrnl -lhal
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Werror -o out/mcpupcie.exe mcpupcie.c -static
cp mcpubar.inf out/
ls -la out
