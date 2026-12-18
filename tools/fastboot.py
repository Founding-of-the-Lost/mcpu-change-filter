"""Patch a 7-series .bit for fast SPI x4 boot, mirroring Vivado's
SPI_BUSWIDTH 4 + CONFIGRATE 50 output (as seen in the vendor bitstream):
  - insert  W BSPI 0x0000026B ; W CMD 0x12 (BSPI_READ)  right after sync
  - set COR0 OSCFSEL[22:17] = 21 (0x022a3fe5 style)
Usage: fastboot.py in.bit out.bit [--show ref.bit]
"""
import struct, sys

SYNC = b"\xaa\x99\x55\x66"
NOOP = 0x20000000

def t1(op, reg, cnt):
    return (1 << 29) | (op << 27) | (reg << 13) | cnt

def show(path):
    d = open(path, "rb").read()
    i = d.find(SYNC)
    print(path)
    print("  ", " ".join(d[i + 4 * k:i + 4 * k + 4].hex() for k in range(0, 20)))

def header_split(d):
    # Xilinx .bit header: fields a..d, then 'e' + 4-byte big-endian length + data
    k = d.find(b"e", 0)
    # walk fields properly
    p = 13  # skip 2-byte len + 9-byte magic + 2-byte 0x0001
    while True:
        key = d[p:p + 1]
        if key == b"e":
            ln, = struct.unpack(">I", d[p + 1:p + 5])
            return d[:p], d[p + 5:p + 5 + ln]
        ln, = struct.unpack(">H", d[p + 1:p + 3])
        p += 3 + ln

def main():
    if "--show" in sys.argv:
        for f in sys.argv[sys.argv.index("--show") + 1:]:
            show(f)
        return
    src, dst = sys.argv[1], sys.argv[2]
    d = open(src, "rb").read()
    head, body = header_split(d)
    i = body.find(SYNC)
    assert i >= 0
    pre, post = body[:i + 4], body[i + 4:]
    words = list(struct.unpack(">%dI" % (len(post) // 4), post[:len(post) // 4 * 4]))
    tail = post[len(post) // 4 * 4:]
    assert tail == b""
    # already patched?
    if t1(2, 31, 1) in words[:8]:
        sys.exit("already has BSPI write")
    assert words[0] == NOOP and words[1] == t1(2, 17, 1), "unexpected start"
    # COR0 patch
    cor0_hdr = t1(2, 9, 1)
    idx = words.index(cor0_hdr)
    old = words[idx + 1]
    new = (old & ~(0x3f << 17)) | (21 << 17)
    words[idx + 1] = new
    ins = [t1(2, 31, 1), 0x0000026B, t1(2, 4, 1), 0x00000012, NOOP]
    words = words[:1] + ins + words[1:]
    newbody = pre + struct.pack(">%dI" % len(words), *words)
    out = head + b"e" + struct.pack(">I", len(newbody)) + newbody
    open(dst, "wb").write(out)
    print("COR0 %08x -> %08x ; inserted %d words ; %d -> %d bytes" % (old, new, len(ins), len(d), len(out)))

main()
