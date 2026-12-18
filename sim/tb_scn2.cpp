// Verilator testbench for scn2 (M2). Models: LiteDRAM native port (in-order, random stalls/latency, random power-up
// contents), PCIe DMA sink with every protocol/fence rule checked, and the host driver/application that rebuilds a
// mirror only from the ring. After every sync: mirror == card memory, bytemap all zero, lines sent == lines written.
//
// usage: tb_scn2 [frames=200] [seed=1] [ring_log2=16]
#include "Vscn2.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <set>
#include <vector>

#ifndef DATA_LINES
#define DATA_LINES 63488
#endif
#ifndef AWBITS
#define AWBITS 17
#endif
static const uint64_t NLINES = DATA_LINES, MEMW = 1ull << AWBITS, BM_BASE = NLINES * 2, BMW = NLINES / 32;
static const uint32_t HOST_BASE = 0x10000000;

static Vscn2 *t;
static std::mt19937_64 rng;
static uint64_t cyc = 0, fails = 0;
static std::vector<uint8_t> mem, mirror, hostmem;
static uint32_t ring_log2 = 16, ring_size;

static void die() { printf("RESULT: FAIL (aborted)\n"); fflush(stdout); exit(1); }
#define FAIL(...) do { fprintf(stderr, "FAIL @%llu: ", (unsigned long long)cyc); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); if (++fails > 20) die(); } while (0)

static bool coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; }

// ---------------- DRAM model
struct Cmd { bool we; uint64_t addr; };
static std::deque<Cmd> cq;                                   // accepted, not executed (in order)
struct Rd { uint64_t ready_at; uint32_t d[8]; };
static std::deque<Rd> rq;
static std::set<uint64_t> written_lines;                     // data lines written by the producer this frame
static double p_cmd = 0.8, p_wd = 0.8, p_dma = 0.85;
static bool perf = false;

// ---------------- DMA model
static bool in_burst = false; static uint32_t b_adr, b_len, b_beat; static std::vector<uint64_t> b_data;
static uint64_t dma_bursts = 0, dma_bytes = 0, status_writes = 0;
static bool dma_armed_model = false;                         // TB's view: DMA enabled

static void tick() {
  // ---- drive inputs from model state
  t->p_cmd_ready = coin(p_cmd);
  bool wd_ok = !cq.empty() && cq.front().we && coin(p_wd);
  t->p_wdata_ready = wd_ok;
  bool rv = !rq.empty() && rq.front().ready_at <= cyc;
  t->p_rdata_valid = rv;
  if (rv) for (int i = 0; i < 8; i++) t->p_rdata_data[i] = rq.front().d[i];
  t->dma_ready = coin(p_dma);
  t->clk = 0; t->eval();
  // ---- sample handshakes (before the edge)
  if (t->p_cmd_valid && t->p_cmd_ready) {
    uint64_t a = t->p_cmd_addr;
    if (a >= MEMW) FAIL("cmd addr out of range %llx", (unsigned long long)a);
    cq.push_back({(bool)t->p_cmd_we, a});
  }
  if (t->p_wdata_valid && t->p_wdata_ready) {
    Cmd c = cq.front(); cq.pop_front();
    uint8_t *w = &mem[c.addr * 32];
    for (int b = 0; b < 32; b++) if ((t->p_wdata_we >> b) & 1) w[b] = (uint8_t)(t->p_wdata_data[b / 4] >> (8 * (b % 4)));
    if (c.addr < BM_BASE) written_lines.insert(c.addr / 2);
    else if (c.addr >= BM_BASE + BMW) FAIL("write beyond bytemap %llx", (unsigned long long)c.addr);
  } else if (t->p_wdata_valid && (cq.empty() || !cq.front().we)) {
    // data offered without a matching write command at the head: allowed only while the cmd is still pending
  }
  if (rv && !t->p_rdata_ready) FAIL("rdata not accepted");
  if (rv) rq.pop_front();
  // execute reads at the head (writes wait for their data above)
  while (!cq.empty() && !cq.front().we) {
    Rd r; r.ready_at = cyc + 8 + (rng() % 24);
    if (!rq.empty() && r.ready_at < rq.back().ready_at) r.ready_at = rq.back().ready_at;
    memcpy(r.d, &mem[cq.front().addr * 32], 32);
    rq.push_back(r); cq.pop_front();
  }
  // DMA
  if (t->dma_valid && t->dma_ready) {
    if (t->dma_first) {
      if (in_burst) FAIL("first while in burst");
      in_burst = true; b_adr = t->dma_adr; b_len = t->dma_len; b_beat = 0; b_data.clear();
      uint32_t lo = HOST_BASE, hi = HOST_BASE + ring_size + 4096;
      if (!dma_armed_model) FAIL("DMA while disarmed");
      if (b_adr < lo || b_adr + b_len * 4 > hi) FAIL("burst outside fence %08x len %u", b_adr, b_len);
      if (b_len == 0 || b_len > 32 || (b_len & 1)) FAIL("bad burst len %u", b_len);
      if ((b_adr & 0x7f) + b_len * 4 > 128) FAIL("burst crosses 128 B %08x len %u", b_adr, b_len);
      if (b_adr & 7) FAIL("burst not 8-byte aligned %08x", b_adr);
    } else if (!in_burst) FAIL("beat without first");
    b_data.push_back(t->dma_dat); b_beat++;
    if (t->dma_last) {
      if (b_beat * 2 != b_len) FAIL("burst beats %u != len %u", b_beat, b_len);
      uint32_t off = b_adr - HOST_BASE;
      if (off + b_len * 4 <= hostmem.size()) memcpy(&hostmem[off], b_data.data(), b_len * 4);
      dma_bursts++; dma_bytes += b_len * 4; if (off == ring_size) status_writes++;
      in_burst = false;
    }
  }
  t->clk = 1; t->eval(); cyc++;
  t->wr = 0; t->rd = 0;
}

static bool reg_wr(uint8_t a, uint32_t d) {
  t->wr = 1; t->wa = a; t->wd = d; t->clk = 0; t->eval();
  bool err = t->wr_err;
  tick();
  tick();   // v38: scn2 acts on an accepted write one cycle later; the real bridge spaces writes by >= 6 cycles
  return !err;
}
static uint32_t reg_rd(uint8_t a) { t->rd = 1; t->ra = a; tick(); t->clk = 1; t->eval(); return t->rdata; }

// ---------------- host side: ring consumer + record parser
static uint32_t host_rp = 0, end_ops = 0; static bool got_end = false;
static uint8_t hdr[8]; static int hdr_n = 0; static uint32_t cur_grp = 0, cur_mask = 0; static int line_bit = -1, line_n = 0;
static uint64_t lines_rx = 0, groups_rx = 0, bytes_rx = 0;
static std::vector<uint8_t> line_buf(64);

static void next_line_bit() {
  while (cur_mask) { int b = __builtin_ctz(cur_mask); cur_mask &= cur_mask - 1; line_bit = b; line_n = 0; return; }
  line_bit = -1;
}
static void host_byte(uint8_t v) {
  bytes_rx++;
  if (line_bit >= 0) {
    line_buf[line_n++] = v;
    if (line_n == 64) {
      uint64_t line = (uint64_t)cur_grp * 32 + line_bit;
      if (line >= NLINES) FAIL("line out of range %llu", (unsigned long long)line);
      else memcpy(&mirror[line * 64], line_buf.data(), 64);
      lines_rx++; next_line_bit();
    }
    return;
  }
  hdr[hdr_n++] = v;
  if (hdr_n == 8) {
    hdr_n = 0;
    uint32_t g, m; memcpy(&g, hdr, 4); memcpy(&m, hdr + 4, 4);
    if (g == 0xffffffffu) { got_end = true; end_ops = m; return; }
    if (g >= BMW || m == 0) FAIL("bad header g=%u m=%08x", g, m);
    cur_grp = g; cur_mask = m; groups_rx++; next_line_bit();
  }
}
static void host_poll() {
  uint32_t wp, ops; memcpy(&wp, &hostmem[ring_size], 4); memcpy(&ops, &hostmem[ring_size + 4], 4);
  if (wp == host_rp) return;
  if (wp - host_rp > ring_size) { FAIL("status wp %u ahead of rp %u by more than the ring", wp, host_rp); return; }
  while (host_rp != wp) { host_byte(hostmem[host_rp & (ring_size - 1)]); host_rp++; }
  if (!reg_wr(0x50, host_rp)) FAIL("rp write rejected");
}
static void wait_idle(uint64_t limit, bool poll) {
  uint64_t start = cyc;
  for (;;) {
    for (int i = 0; i < 64; i++) tick();
    if (poll) host_poll();
    if (!(reg_rd(0x04) & 1)) break;
    if (cyc - start > limit) { FAIL("timeout waiting for idle"); die(); }
  }
  if (poll) { for (int i = 0; i < 200; i++) tick(); host_poll(); }
}

static uint64_t check_mirror(const char *what) {
  uint64_t bad = 0;
  for (uint64_t l = 0; l < NLINES; l++) if (memcmp(&mem[l * 64], &mirror[l * 64], 64)) { if (!bad) fprintf(stderr, "  first bad line %llu\n", (unsigned long long)l); bad++; }
  if (bad) FAIL("%s: %llu lines differ", what, (unsigned long long)bad);
  return bad;
}
static void check_bytemap_zero() {
  for (uint64_t i = BM_BASE * 32; i < (BM_BASE + BMW) * 32; i++) if (mem[i]) { FAIL("bytemap byte %llu not zero", (unsigned long long)(i - BM_BASE * 32)); return; }
}
static void sync(int cmd) {
  got_end = false; lines_rx = groups_rx = 0;
  uint32_t ops0 = reg_rd(0x58);
  if (!reg_wr(0x18, cmd)) FAIL("sync command rejected");
  wait_idle(400000000ull, true);
  if (!got_end) FAIL("no END record");
  if (end_ops != ops0 + 1) FAIL("END ops %u expected %u", end_ops, ops0 + 1);
  if (hdr_n || line_bit >= 0) FAIL("parser mid-record after END");
  if (reg_rd(0x24) != lines_rx) FAIL("lines_sent %u != received %llu", reg_rd(0x24), (unsigned long long)lines_rx);
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  int frames = argc > 1 ? atoi(argv[1]) : 200;
  perf = getenv("PERF") != nullptr;
  rng.seed(argc > 2 ? atoll(argv[2]) : 1);
  ring_log2 = argc > 3 ? atoi(argv[3]) : 16; ring_size = 1u << ring_log2;
  mem.resize(MEMW * 32); mirror.assign(NLINES * 64, 0); hostmem.assign(ring_size + 4096, 0);
  for (auto &b : mem) b = (uint8_t)rng();                     // DDR3 power-up garbage, including the bytemap
  t = new Vscn2;
  t->reset = 1; for (int i = 0; i < 4; i++) tick(); t->reset = 0; tick();
  t->ddr_ready = 0;
  if (reg_wr(0x18, 4)) FAIL("command accepted before DDR ready");
  t->ddr_ready = 1;
  printf("scn2 sim: %llu lines (%llu MiB), ring %u KiB, %d frames\n", (unsigned long long)NLINES,
         (unsigned long long)(NLINES * 64 >> 20), ring_size >> 10, frames);
  if (reg_rd(0x00) != 0x324e4353) FAIL("ID");
  // negative: sync before DMA is armed is rejected; bad configs rejected
  if (reg_wr(0x18, 2)) FAIL("sync accepted without DMA");
  if (reg_wr(0x44, 11) || reg_wr(0x40, 0x123)) FAIL("bad ring config accepted");
  reg_wr(0x40, HOST_BASE); reg_wr(0x44, ring_log2);
  t->dma_bme = 1;
  reg_wr(0x48, 1); dma_armed_model = true;
  if (reg_wr(0x44, 20)) FAIL("ring size change accepted while armed");
  // INIT, then FULL sync: mirror starts equal to the card
  reg_wr(0x18, 4); wait_idle(100000000ull, false); check_bytemap_zero();
  written_lines.clear(); sync(3); check_mirror("initial FULL");
  printf("initial FULL: %llu lines, %llu bytes on the ring, %llu cycles\n", (unsigned long long)lines_rx, (unsigned long long)bytes_rx, (unsigned long long)cyc);
  // negative control for the checker itself
  fprintf(stderr, "(negative control: one mirror byte flipped on purpose; the FAIL line below is expected)\n");
  mirror[12345] ^= 1; if (!check_mirror("negative control")) { fprintf(stderr, "checker failed to see a flipped byte\n"); return 1; }
  fails--; mirror[12345] ^= 1;
  printf("negative control: checker caught a deliberately flipped mirror byte\n");
  uint64_t tot_lines = 0, tot_written = 0, tot_bytes0 = bytes_rx;
  const uint32_t ks[] = {0, 1, 7, 100, (uint32_t)(NLINES / 100), (uint32_t)(NLINES / 10), (uint32_t)(NLINES / 2), 2000};
  for (int f = 1; f <= frames; f++) {
    uint32_t k = ks[rng() % 8], run = 1 + (coin(0.5) ? 0 : rng() % 256), wm = rng() & 1;
    p_cmd = 0.5 + 0.5 * coin(0.7); p_wd = 0.5 + 0.5 * coin(0.7); p_dma = coin(0.2) ? 0.3 : 0.9;
    if (perf) {   // no random stalls; 1% of lines per frame, alternating scattered (run 1) and clustered (run 256)
      k = NLINES / 100; run = (f & 1) ? 1 : 256; wm = 0; p_cmd = p_wd = p_dma = 1.0;
    }
    reg_wr(0x08, k); reg_wr(0x10, run); reg_wr(0x14, wm);
    written_lines.clear();
    uint64_t c0 = cyc; reg_wr(0x18, 1); wait_idle(100000000ull, false); uint64_t c_frame = cyc - c0;
    if (reg_rd(0x1c) != (uint32_t)f) FAIL("frame count");
    size_t distinct = written_lines.size();
    uint64_t b0 = bytes_rx; c0 = cyc;
    bool disarm = !perf && f % 37 == 0 && k > 1000;                    // safety: disarm mid-sync, sync must still finish
    if (disarm) {
      got_end = false; reg_wr(0x18, 2); for (int i = 0; i < 3000; i++) tick();
      reg_wr(0x48, 0); dma_armed_model = false;
      wait_idle(400000000ull, false);
      uint32_t viol = reg_rd(0x4c) >> 16;
      printf("frame %d: disarmed mid-sync -> %u bursts dropped (violations), sync finished\n", f, viol);
      if (!viol) FAIL("no violations counted after disarm");
      // recover: re-arm (fresh ring), resync everything
      for (int i = 0; i < 100; i++) tick();
      memset(hostmem.data(), 0, hostmem.size()); host_rp = 0; hdr_n = 0; line_bit = -1;
      reg_wr(0x48, 1); dma_armed_model = true;
      sync(3); check_mirror("FULL after disarm");
      continue;
    }
    sync(2);
    uint64_t c_sync = cyc - c0, bytes = bytes_rx - b0;
    if (lines_rx != distinct) FAIL("frame %d: sent %llu lines, %zu written", f, (unsigned long long)lines_rx, distinct);
    check_mirror("after DELTA"); check_bytemap_zero();
    if (reg_rd(0x30)) FAIL("anomalies %u", reg_rd(0x30));
    tot_lines += lines_rx; tot_written += distinct;
    if (f <= 10 || f % 50 == 0 || k == NLINES / 100)
      printf("frame %3d: k=%-6u run=%-3u mode=%u | written %6zu lines, sent %6llu lines in %5llu groups, %8llu B (%.3fx ideal-dense) | frame %7llu cyc, sync %8llu cyc\n",
             f, k, run, wm, distinct, (unsigned long long)lines_rx, (unsigned long long)groups_rx, (unsigned long long)bytes,
             distinct ? (double)bytes / (distinct * 64.0) : 0.0, (unsigned long long)c_frame, (unsigned long long)c_sync);
    if (perf) printf("PERF frame %d run %u: %zu lines, sync %.1f cycles/line, %.2f ring bytes/line\n", f, run, distinct, (double)c_sync / distinct, (double)bytes / distinct);
    if (f % 25 == 0) { uint64_t c1 = cyc; sync(3); check_mirror("periodic FULL"); if (perf) printf("PERF FULL sync: %.1f cycles/line\n", (double)(cyc - c1) / NLINES); }
  }
  uint32_t viol = reg_rd(0x4c) >> 16;
  printf("done: %llu cycles, %llu lines sent / %llu written, %llu DMA bursts, %llu status writes, violations %u (expected only from disarm tests)\n",
         (unsigned long long)cyc, (unsigned long long)tot_lines, (unsigned long long)tot_written, (unsigned long long)dma_bursts,
         (unsigned long long)status_writes, viol);
  printf("RESULT: %s (%llu failures)\n", fails ? "FAIL" : "PASS", (unsigned long long)fails);
  delete t;
  return fails ? 1 : 0;
}
