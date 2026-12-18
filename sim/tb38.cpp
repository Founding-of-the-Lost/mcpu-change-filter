// Integration testbench: AXI-Lite (sys 40 MHz) -> mailbox38 -> scn2_bridge -> scn2 (DDR ~81.3 MHz, non-integer ratio).
// Same DRAM / DMA / host models and checks as tb_scn2, plus: C11 register decode unchanged, SCN2 window errors,
// sys-side fence, and "after the disarm write completes no new burst starts".
// usage: tb38 [frames=60] [seed=1] [ring_log2=16]
#include "Vtb38_top.h"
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
static const uint64_t SYS_HALF = 12500; static uint64_t DDR_HALF = 6150;   // ps: 40 MHz and ~81.3 MHz (env DDR_HALF_PS overrides)

static Vtb38_top *t;
static std::mt19937_64 rng;
static uint64_t now_ps = 0, next_s = SYS_HALF, next_d = 6150, scyc = 0, dcyc = 0, fails = 0;
static std::vector<uint8_t> mem, mirror, hostmem;
static uint32_t ring_size;
static void die() { printf("RESULT: FAIL (aborted)\n"); fflush(stdout); exit(1); }
#define FAIL(...) do { fprintf(stderr, "FAIL @%llu: ", (unsigned long long)scyc); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); if (++fails > 20) die(); } while (0)
static bool coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; }

// ---------------- DRAM model (DDR clock)
struct Cmd { bool we; uint64_t addr; };
static std::deque<Cmd> cq; struct Rd { uint64_t at; uint32_t d[8]; }; static std::deque<Rd> rq;
static std::set<uint64_t> written_lines;
static double p_cmd = 0.8, p_wd = 0.8, p_dma = 0.85;
static void ddr_edge() {
  t->p_cmd_ready = coin(p_cmd);
  t->p_wdata_ready = !cq.empty() && cq.front().we && coin(p_wd);
  bool rv = !rq.empty() && rq.front().at <= dcyc;
  t->p_rdata_valid = rv;
  if (rv) for (int i = 0; i < 8; i++) t->p_rdata_data[i] = rq.front().d[i];
  t->eval();
  if (t->p_cmd_valid && t->p_cmd_ready) {
    if (t->p_cmd_addr >= MEMW) FAIL("cmd addr");
    cq.push_back({(bool)t->p_cmd_we, (uint64_t)t->p_cmd_addr});
  }
  if (t->p_wdata_valid && t->p_wdata_ready) {
    Cmd c = cq.front(); cq.pop_front(); uint8_t *w = &mem[c.addr * 32];
    for (int b = 0; b < 32; b++) if ((t->p_wdata_we >> b) & 1) w[b] = (uint8_t)(t->p_wdata_data[b / 4] >> (8 * (b % 4)));
    if (c.addr < BM_BASE) written_lines.insert(c.addr / 2);
  }
  if (rv && !t->p_rdata_ready) FAIL("rdata not accepted");
  if (rv) rq.pop_front();
  while (!cq.empty() && !cq.front().we) {
    Rd r; r.at = dcyc + 8 + (rng() % 24); if (!rq.empty() && r.at < rq.back().at) r.at = rq.back().at;
    memcpy(r.d, &mem[cq.front().addr * 32], 32); rq.push_back(r); cq.pop_front();
  }
}

// ---------------- DMA sink + AXI-Lite master (sys clock)
static bool in_burst = false; static uint32_t b_adr, b_len, b_beat; static std::vector<uint64_t> b_data;
static uint64_t dma_bursts = 0; static bool dma_armed_model = false;
enum { AX_IDLE, AX_W, AX_B, AX_AR, AX_R };
static int ax = AX_IDLE; static bool aw_done, w_done; static uint32_t ax_addr, ax_data, ax_resp, ax_rdata;
static void sys_edge() {
  t->dma_ready = coin(p_dma);
  t->eval();
  if (t->dma_valid && t->dma_ready) {
    if (t->dma_first) {
      if (in_burst) FAIL("first while in burst");
      in_burst = true; b_adr = t->dma_adr; b_len = t->dma_len; b_beat = 0; b_data.clear();
      if (!dma_armed_model) FAIL("new burst after disarm completed");
      if (b_adr < HOST_BASE || b_adr + b_len * 4 > HOST_BASE + ring_size + 4096) FAIL("burst outside fence %08x", b_adr);
      if (b_len == 0 || b_len > 32 || (b_len & 1)) FAIL("bad len %u", b_len);
      if ((b_adr & 0x7f) + b_len * 4 > 128) FAIL("crosses 128 B");
    } else if (!in_burst) FAIL("beat without first");
    b_data.push_back(t->dma_dat); b_beat++;
    if (t->dma_last) {
      if (b_beat * 2 != b_len) FAIL("beats %u len %u", b_beat, b_len);
      uint32_t off = b_adr - HOST_BASE; memcpy(&hostmem[off], b_data.data(), b_len * 4);
      dma_bursts++; in_burst = false;
    }
  } else if (in_burst && !t->dma_valid) FAIL("gap inside a burst");
  // AXI-Lite master
  switch (ax) {
    case AX_W:
      if (t->s_awvalid && t->s_awready) aw_done = true;
      if (t->s_wvalid && t->s_wready) w_done = true;
      break;
    case AX_B: if (t->s_bvalid) { ax_resp = t->s_bresp; ax = AX_IDLE; } break;
    case AX_AR: if (t->s_arvalid && t->s_arready) ax = AX_R; break;
    case AX_R: if (t->s_rvalid) { ax_resp = t->s_rresp; ax_rdata = t->s_rdata; ax = AX_IDLE; } break;
  }
}
static void after_sys_edge() {
  t->s_awvalid = ax == AX_W && !aw_done; t->s_wvalid = ax == AX_W && !w_done;
  if (ax == AX_W && aw_done && w_done) ax = AX_B;
  t->s_bready = ax == AX_B; t->s_arvalid = ax == AX_AR; t->s_rready = ax == AX_R;
}
static bool ddr_stopped = false;
static void step() {
  if (ddr_stopped && next_d <= next_s) next_d = next_s + 1;   // DDR clock frozen: its edges never come first
  if (next_s <= next_d) {
    now_ps = next_s; next_s += SYS_HALF;
    if (!t->sclk) { sys_edge(); t->sclk = 1; t->eval(); scyc++; after_sys_edge(); t->eval(); }
    else { t->sclk = 0; t->eval(); }
  } else {
    now_ps = next_d; next_d += DDR_HALF;
    if (!t->dclk) { ddr_edge(); t->dclk = 1; t->eval(); dcyc++; }
    else { t->dclk = 0; t->eval(); }
  }
}
static void sys_cycles(int n) { uint64_t e = scyc + n; while (scyc < e) step(); }
static uint32_t axi_wr(uint32_t a, uint32_t d) {
  ax = AX_W; aw_done = w_done = false; t->s_awaddr = a; t->s_wdata = d; t->s_wstrb = 15; after_sys_edge();
  uint64_t lim = scyc + 2000; while (ax != AX_IDLE) { step(); if (scyc > lim) { FAIL("AXI write timeout %03x", a); die(); } }
  return ax_resp;
}
static uint32_t axi_rd(uint32_t a, uint32_t *resp = nullptr) {
  ax = AX_AR; t->s_araddr = a; after_sys_edge();
  uint64_t lim = scyc + 2000; while (ax != AX_IDLE) { step(); if (scyc > lim) { FAIL("AXI read timeout %03x", a); die(); } }
  if (resp) *resp = ax_resp; else if (ax_resp) FAIL("read %03x error %u", a, ax_resp);
  return ax_rdata;
}
static bool sw(uint8_t off, uint32_t d) { return axi_wr(0x400 + off, d) == 0; }
static uint32_t sr(uint8_t off) { return axi_rd(0x400 + off); }

// ---------------- host ring consumer (same format as tb_scn2)
static uint32_t host_rp = 0, end_ops = 0; static bool got_end = false;
static uint8_t hdr[8]; static int hdr_n = 0; static uint32_t cur_grp, cur_mask; static int line_bit = -1, line_n = 0;
static uint64_t lines_rx = 0, bytes_rx = 0; static uint8_t lbuf[64];
static void next_bit() { if (cur_mask) { line_bit = __builtin_ctz(cur_mask); cur_mask &= cur_mask - 1; line_n = 0; } else line_bit = -1; }
static void host_byte(uint8_t v) {
  bytes_rx++;
  if (line_bit >= 0) { lbuf[line_n++] = v; if (line_n == 64) { uint64_t l = (uint64_t)cur_grp * 32 + line_bit; if (l < NLINES) memcpy(&mirror[l * 64], lbuf, 64); else FAIL("line range"); lines_rx++; next_bit(); } return; }
  hdr[hdr_n++] = v;
  if (hdr_n == 8) { hdr_n = 0; uint32_t g, m; memcpy(&g, hdr, 4); memcpy(&m, hdr + 4, 4);
    if (g == 0xffffffffu) { got_end = true; end_ops = m; return; }
    if (g >= BMW || !m) FAIL("bad header"); cur_grp = g; cur_mask = m; next_bit(); }
}
static void host_poll() {
  uint32_t wp; memcpy(&wp, &hostmem[ring_size], 4);
  if (wp == host_rp) return;
  if (wp - host_rp > ring_size) { FAIL("status wp ahead by more than the ring"); return; }
  while (host_rp != wp) { host_byte(hostmem[host_rp & (ring_size - 1)]); host_rp++; }
  if (!sw(0x50, host_rp)) FAIL("rp write rejected");
}
static void wait_idle(bool poll) {
  for (uint64_t lim = scyc + 200000000ull;;) {
    sys_cycles(64); if (poll) host_poll();
    if (!(sr(0x04) & 1)) break;
    if (scyc > lim) { FAIL("timeout"); die(); }
  }
  if (poll) { sys_cycles(400); host_poll(); }
}
static uint64_t check_mirror(const char *w) {
  uint64_t bad = 0; for (uint64_t l = 0; l < NLINES; l++) if (memcmp(&mem[l * 64], &mirror[l * 64], 64)) bad++;
  if (bad) FAIL("%s: %llu lines differ", w, (unsigned long long)bad); return bad;
}
static void check_bm_zero() { for (uint64_t i = BM_BASE * 32; i < (BM_BASE + BMW) * 32; i++) if (mem[i]) { FAIL("bytemap not zero"); return; } }
// C11 mailbox path against the fake engine in tb38_top: control/arguments readback, command, status, all 40 result
// words, error responses, acknowledge closes the window. Exercises the two-stage local read decode.
static void c11_test(int n) {
  for (int i = 0; i < n; i++) {
    uint32_t op = rng() & 0xff, fl = rng() & 0xff, a[4], r;
    for (int k = 0; k < 4; k++) a[k] = (uint32_t)rng();
    if (axi_wr(0x020, op | fl << 8)) FAIL("c11 control write");
    for (int k = 0; k < 4; k++) if (axi_wr(0x024 + 4 * k, a[k])) FAIL("c11 arg write");
    if (axi_rd(0x020) != (op | fl << 8)) FAIL("c11 control readback");
    for (int k = 0; k < 4; k++) if (axi_rd(0x024 + 4 * k) != a[k]) FAIL("c11 arg %d readback", k);
    axi_rd(0x100, &r); if (r != 2) FAIL("c11 result window open before a command");
    uint32_t seq = 0x1000 + i;
    if (axi_wr(0x034, seq)) FAIL("c11 command rejected");
    int t = 0; while (!(axi_rd(0x008) & 2)) if (++t > 100) { FAIL("c11 no result"); break; }
    if (axi_rd(0x00c) != seq) FAIL("c11 seq");
    if (axi_rd(0x010) != (op ^ 0x5a)) FAIL("c11 status");
    for (uint32_t w = 0; w < 40; w++) {
      uint32_t e = a[w % 4] ^ (w * 0x9e3779b9u) ^ (fl << 24 | op << 16); if (w == 39) e &= 0xffff;
      uint32_t v = axi_rd(0x100 + 4 * w, &r);
      if (r || v != e) FAIL("c11 result word %u: %08x expected %08x resp %u", w, v, e, r);
    }
    axi_rd(0x102, &r); if (r != 2) FAIL("c11 misaligned read not an error");
    axi_rd(0x1a0, &r); if (r != 2) FAIL("c11 read past the window not an error");
    if (axi_wr(0x038, seq)) FAIL("c11 acknowledge");
    axi_rd(0x100, &r); if (r != 2) FAIL("c11 result window still open after acknowledge");
  }
}
static void sync(int cmd) {
  got_end = false; lines_rx = 0; uint32_t ops0 = sr(0x58);
  if (!sw(0x18, cmd)) FAIL("sync rejected");
  wait_idle(true);
  if (!got_end) FAIL("no END"); if (end_ops != ops0 + 1) FAIL("END ops");
  if (sr(0x24) != lines_rx) FAIL("lines_sent mismatch");
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  int frames = argc > 1 ? atoi(argv[1]) : 60; rng.seed(argc > 2 ? atoll(argv[2]) : 1);
  ring_size = 1u << (argc > 3 ? atoi(argv[3]) : 16);
  mem.resize(MEMW * 32); for (auto &b : mem) b = (uint8_t)rng();
  mirror.assign(NLINES * 64, 0); hostmem.assign(ring_size + 4096, 0);
  if (getenv("DDR_HALF_PS")) DDR_HALF = next_d = atoll(getenv("DDR_HALF_PS"));
  t = new Vtb38_top; t->sclk = 0; t->dclk = 0; t->sreset = 1; t->dreset = 1; t->ddr_ready = 0; t->dma_bme = 0;
  for (int i = 0; i < 40; i++) step();
  t->sreset = 0; t->dreset = 0; sys_cycles(4);
  printf("tb38: mailbox38 + bridge + scn2, %llu lines, ring %u KiB, sys 40 MHz / ddr %.1f MHz\n",
         (unsigned long long)NLINES, ring_size >> 10, 1e6 / (2.0 * DDR_HALF));
  // mailbox: C11 side unchanged, SCN2 window, errors
  if (axi_rd(0x000) != 0x3150434d) FAIL("C11 ID");
  if (sr(0x00) != 0x324e4353) FAIL("SCN2 ID through bridge");
  uint32_t r; axi_rd(0x500, &r); if (r != 2) FAIL("0x500 read not an error");
  if (axi_wr(0x4fc, 1) != 2) FAIL("0x4fc write not an error");
  if (axi_wr(0x402, 1) != 2) FAIL("misaligned write not an error");
  axi_rd(0x4fc);
  c11_test(200); printf("C11 mailbox: 200 commands through the fake engine, all result words and errors ok\n");
  { // DDR clock dead: SCN2 accesses must fail within the watchdog, C11 must keep working, then recover
    ddr_stopped = true;
    uint64_t c0 = scyc; uint32_t r1, r2, r3; uint32_t v = axi_rd(0x400, &r1);
    uint64_t took = scyc - c0;
    if (r1 != 2 || v != 0xffffffffu) FAIL("dead DDR clock: SCN2 read resp %u data %08x", r1, v);
    if (took > 1100) FAIL("watchdog took %llu cycles", (unsigned long long)took);
    if (axi_rd(0x000) != 0x3150434d) FAIL("C11 blocked while bridge dead");
    uint32_t st = axi_rd(0x4fc); if (!((st >> 30) & 1) || ((st >> 16) & 0xff) != 1) FAIL("0x4fc dead/timeouts %08x", st);
    c0 = scyc; axi_rd(0x404, &r2); if (r2 != 2 || scyc - c0 > 20) FAIL("second SCN2 read while dead: resp %u, %llu cycles", r2, (unsigned long long)(scyc - c0));
    if (axi_wr(0x410, 5) != 2) FAIL("SCN2 write while dead not an error");
    ddr_stopped = false; sys_cycles(100);
    st = axi_rd(0x4fc); if ((st >> 30) & 1) FAIL("bridge still dead after DDR clock returned %08x", st);
    if (axi_rd(0x400, &r3) != 0x324e4353 || r3) FAIL("SCN2 not back after DDR clock returned");
    printf("dead DDR clock: SCN2 read failed after %llu sys cycles, C11 unaffected, recovered\n", (unsigned long long)took);
  }
  if (sw(0x18, 4)) FAIL("command accepted before ddr_ready");
  t->ddr_ready = 1;
  if (sw(0x18, 2)) FAIL("sync accepted without DMA");
  if (sw(0x44, 11)) FAIL("bad ring size accepted");
  sw(0x40, HOST_BASE); sw(0x44, __builtin_ctz(ring_size));
  t->dma_bme = 1; if (!sw(0x48, 1)) FAIL("arm rejected"); dma_armed_model = true;
  if (sw(0x44, 20)) FAIL("ring change accepted while armed");
  sw(0x18, 4); wait_idle(false); check_bm_zero();
  sync(3); check_mirror("initial FULL");
  printf("initial FULL ok: %llu ring bytes, %llu sys cycles\n", (unsigned long long)bytes_rx, (unsigned long long)scyc);
  const uint32_t ks[] = {0, 1, 7, 100, (uint32_t)(NLINES / 100), (uint32_t)(NLINES / 10), (uint32_t)(NLINES / 2), 2000};
  uint64_t tot = 0;
  for (int f = 1; f <= frames; f++) {
    uint32_t k = (f % 13 == 0 || f % 17 == 0) ? (uint32_t)(NLINES / 2) : ks[rng() % 8], run = 1 + (coin(0.5) ? 0 : rng() % 256), wm = rng() & 1;
    p_cmd = 0.5 + 0.5 * coin(0.7); p_wd = 0.5 + 0.5 * coin(0.7); p_dma = coin(0.2) ? 0.3 : 0.95;
    sw(0x08, k); sw(0x10, run); sw(0x14, wm); written_lines.clear();
    sw(0x18, 1); wait_idle(false);
    size_t distinct = written_lines.size();
    if (f % 17 == 0) {     // DDR clock dies mid-sync: a read times out (bridge dead), then the disarm write - refused
      // at the mailbox - must still close the sys-side fence: after the clock returns, no burst may start
      sw(0x18, 2); sys_cycles(200);
      ddr_stopped = true;
      uint32_t r1; axi_rd(0x454, &r1); if (r1 != 2) FAIL("read with dead DDR clock not an error");
      axi_wr(0x448, 0); dma_armed_model = false;
      sys_cycles(3000); ddr_stopped = false;
      for (int i = 0; i < 100 && ((axi_rd(0x4fc) >> 30) & 1); i++) sys_cycles(50);
      // keep SCN2 producing (free ring space without parsing): with the fence closed every burst must be refused
      for (int i = 0; i < 8; i++) { sw(0x50, sr(0x54));
        if (getenv("DBG")) printf("  dbg f%d i%d: st04 %08x wp %u ops %u 4c %08x 4fc %08x bursts %llu\n", f, i, sr(0x04), sr(0x54), sr(0x58), sr(0x4c), axi_rd(0x4fc), (unsigned long long)dma_bursts);
        sys_cycles(400); }
      if (!sw(0x48, 0)) FAIL("disarm after recovery rejected");      // now SCN2 itself stops too
      wait_idle(false); sys_cycles(500);
      uint32_t fence = axi_rd(0x4fc);
      printf("frame %d: DDR clock died mid-sync; watchdog timeouts %u, sys-fence refusals %u, quiet %u\n", f, (fence >> 16) & 0xff, fence & 0xffff, fence >> 31);
      memset(hostmem.data(), 0, hostmem.size()); host_rp = 0; hdr_n = 0; line_bit = -1;
      if (!sw(0x48, 1)) FAIL("re-arm"); dma_armed_model = true;
      sync(3); check_mirror("FULL after dead clock"); continue;
    }
    if (f % 13 == 0) {     // disarm mid-sync: after the disarm write completes, no new burst may start
      sw(0x18, 2); sys_cycles(1500);
      if (!sw(0x48, 0)) FAIL("disarm rejected"); dma_armed_model = false;
      wait_idle(false); sys_cycles(500);
      uint32_t fence = axi_rd(0x4fc);
      printf("frame %d: disarmed mid-sync; ring drops %u, sys-fence refusals %u, quiet %u\n", f, sr(0x4c) >> 16, fence & 0xffff, fence >> 31);
      if (!(fence >> 31)) FAIL("not quiet after disarm");
      memset(hostmem.data(), 0, hostmem.size()); host_rp = 0; hdr_n = 0; line_bit = -1;
      if (!sw(0x48, 1)) FAIL("re-arm"); dma_armed_model = true;
      sync(3); check_mirror("FULL after disarm"); continue;
    }
    sync(2);
    if (lines_rx != distinct) FAIL("frame %d: sent %llu, written %zu", f, (unsigned long long)lines_rx, distinct);
    check_mirror("after DELTA"); check_bm_zero(); tot += lines_rx;
    if (f <= 6 || f % 20 == 0) printf("frame %3d: k=%-6u run=%-3u mode=%u written %6zu sent %6llu ok\n", f, k, run, wm, distinct, (unsigned long long)lines_rx);
  }
  printf("done: %llu sys cycles, %llu delta lines, %llu bursts; C11 ID still %08x\n", (unsigned long long)scyc, (unsigned long long)tot,
         (unsigned long long)dma_bursts, axi_rd(0x000));
  printf("RESULT: %s (%llu failures)\n", fails ? "FAIL" : "PASS", (unsigned long long)fails);
  delete t; return fails ? 1 : 0;
}
