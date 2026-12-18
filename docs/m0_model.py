"""M0: desk prediction for the 1 GB on-card producer experiment (no hardware).

Compares, per frame, keeping a host mirror of a 1 GiB card-resident buffer exact:
  A  full copy        : card DMAs all 1 GiB (via a ring buffer); host copies chunks into the mirror
  B  full copy + diff : as A, but the host diffs each chunk against the mirror while copying (fused pass)
  C  card deltas      : card DMAs only dirty 64 B lines + a 4 B list entry each; host applies them
  ideal               : bytes that actually changed

Inputs (M = measured on this PC/card, A = assumption):
  M  DMA payload rate, Gen1 x1, 256 KB full copies: 2.8-3.4 ms  -> ~85 MB/s effective
  M  fixed cost per DMA sync op (empty dirty sync): ~13 us
  M  CPU fused diff+update of a DMA'd snapshot: 1 GiB in ~90 ms (memdiff.exe, one core)
  A  host memcpy into the mirror: ~12 GB/s (same order as the measured diff rate)
  A  per dirty line host apply cost (scattered 64 B copy + list decode): ~15 ns
  A  ring buffer 4 MB, one DMA op per ring fill
  A  card-side DDR3 reads are not the bottleneck (DDR3-800 x32 ~3.2 GB/s peak vs 85 MB/s link)
Change model: a fraction p of the 16,777,216 lines (64 B) is dirty per frame; each dirty line has w changed
8-byte words (w=8: dense, the whole line changed; w=1: one word per line, worst case for line granularity).
"""
GiB = 1 << 30
LINE = 64
LINES = GiB // LINE
RING = 4 << 20

LINKS = {'Gen1 x1 (measured ~85 MB/s)': 85e6, 'Gen2 x4 (est. ~1.4 GB/s)': 1.4e9}
OP_S = 13e-6
DIFF_BPS = GiB / 0.090
MEMCPY_BPS = 12e9
APPLY_LINE_S = 15e-9


def frame(p, w, link):
    dirty = p * LINES
    ideal = dirty * w * 8
    # A / B: whole GiB over the link, in ring-sized DMA ops
    ops_full = GiB / RING
    a_wall = GiB / link + ops_full * OP_S
    a_cpu = GiB / MEMCPY_BPS
    b_wall = a_wall
    b_cpu = GiB / DIFF_BPS          # fused diff+copy pass replaces the plain copy
    # C: dirty lines + 4 B list entry per line, plus a 32 KB page summary read
    c_bytes = dirty * (LINE + 4) + 32 * 1024
    c_ops = max(1.0, c_bytes / RING)
    c_wall = c_bytes / link + c_ops * OP_S
    c_cpu = dirty * APPLY_LINE_S + dirty * LINE / MEMCPY_BPS
    return dict(ideal=ideal, a_wall=a_wall, a_cpu=a_cpu, b_wall=b_wall, b_cpu=b_cpu, c_bytes=c_bytes, c_wall=c_wall, c_cpu=c_cpu)


def fmt_t(s):
    return f'{s*1e3:9.2f} ms' if s < 1 else f'{s:9.2f} s '


def main():
    out = []
    for name, link in LINKS.items():
        out.append(f'\n### {name}\n')
        out.append('| changed lines | A full copy | B copy+diff (CPU) | C deltas (CPU) | C vs B wall | C vs B CPU | C bytes / ideal (dense / 1 word) |')
        out.append('|---|---|---|---|---|---|---|')
        for p in [0.001, 0.01, 0.10, 0.50]:
            d = frame(p, 8, link); s = frame(p, 1, link)
            out.append(f'| {p*100:g}% | {fmt_t(d["a_wall"])} | {fmt_t(d["b_wall"])} ({fmt_t(d["b_cpu"]).strip()}) | '
                       f'{fmt_t(d["c_wall"])} ({fmt_t(d["c_cpu"]).strip()}) | {d["b_wall"]/d["c_wall"]:6.1f}x | '
                       f'{d["b_cpu"]/d["c_cpu"]:6.1f}x | {d["c_bytes"]/d["ideal"]:.2f} / {s["c_bytes"]/s["ideal"]:.1f} |')
        # crossover: change fraction where C wall == B wall
        lo, hi = 1e-6, 1.0
        for _ in range(60):
            mid = (lo + hi) / 2
            r = frame(mid, 8, link)
            lo, hi = (mid, hi) if r['c_wall'] < r['b_wall'] else (lo, mid)
        out.append(f'\nWall-time crossover (C no longer faster than B): ~{lo*100:.0f}% of lines changed.')
    print('\n'.join(out))


if __name__ == '__main__':
    main()
