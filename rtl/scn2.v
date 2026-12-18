// SCN2: hardware change filter for a DDR3-resident buffer (M2, simulation first).
//
// Data region: DATA_LINES x 64-byte lines at the start of DDR3. Every line the on-card producer writes is marked
// in a dirty BYTEMAP (one byte per line, also in DDR3, right after the data) with a byte-masked write: no
// read-modify-write. Marks to the same 32-byte bytemap word are combined. An on-chip SUMMARY (one bit per
// bytemap word = 32 lines = 2 KiB of data) says which bytemap words are non-zero, so a sync walks only those.
//
// Sync output (to the host ring, 8-byte little-endian beats):
//   record header {mask[31:0], group[31:0]} then one 64-byte line per set mask bit (line = group*32 + bit),
//   DELTA: only dirty groups/lines, the bytemap word and summary bit are cleared as they are sent.
//   FULL : every group, mask 0xFFFFFFFF (tracking state is left untouched).
//   END  : {ops_seq, 32'hFFFFFFFF} closes every sync.
// Producer and sync never run at the same time (frame, then sync), so a sync is a consistent snapshot.
//
// Registers (byte offsets, word access):
//  0x00 R 'SCN2'                0x04 R {27'd0, ddr ready, ring idle, dma bme, dma en, busy}
//  Every command is rejected until ddr_ready (otherwise it would wait forever on an uninitialised controller).
//  0x08 RW writes per frame (24 bit)   0x0c RW xorshift32 state (non-zero)
//  0x10 RW run length 1..256 (consecutive lines per random start)   0x14 RW write mode: 0 whole line, 1 one 8-byte word
//  0x18 W  command: 1 FRAME, 2 SYNC DELTA, 3 SYNC FULL, 4 INIT (zero bytemap + summary). 2/3 need DMA enabled + bus master.
//  0x1c R frames   0x20 R line writes   0x24 R lines sent by last sync   0x28 R groups sent by last sync
//  0x2c R clocks of last command        0x30 R anomalies (summary bit set but bytemap word empty)
//  0x40 RW ring base, bus address (4 KiB aligned)          - write rejected while enabled
//  0x44 RW ring size log2 (12..24 -> 4 KiB..16 MiB)        - write rejected while enabled
//  0x48 RW DMA control bit0 enable (enabling resets wp and rp to 0). Disarm accepted in any state.
//  0x4c R  {violations[15:0], 14'd0, bme, en}    0x50 RW host read pointer (bytes consumed, mod 2^32)
//  0x54 R  card write pointer (bytes produced)   0x58 R ring operations completed
// Host buffer: [base, base+size) ring, [base+size, base+size+8) status {ops, wp}; fence = [base, base+size+4096).
module scn2 #(
  parameter integer DATA_LINES = 16252928,   // multiple of 2048; 16252928 = 992 MiB
  parameter integer LBITS = 24,              // 2^LBITS >= DATA_LINES
  parameter integer AW = 25                  // native port address width (32-byte words)
)(
  input clk, input reset,
  input ddr_ready,                           // DDR3 initialised and under controller (hardware) control
  input wr, input [7:0] wa, input [31:0] wd, output wr_err,
  input rd, input [7:0] ra, output reg [31:0] rdata,
  // LiteDRAM native user port (256-bit)
  output p_cmd_valid, input p_cmd_ready, output p_cmd_we, output [AW-1:0] p_cmd_addr,
  output p_wdata_valid, input p_wdata_ready, output [255:0] p_wdata_data, output [31:0] p_wdata_we,
  input p_rdata_valid, output p_rdata_ready, input [255:0] p_rdata_data,
  // DMA write stream (same contract as mcpu_scan)
  output dma_valid, input dma_ready, output dma_first, output dma_last,
  output [31:0] dma_adr, output [9:0] dma_len, output [63:0] dma_dat, input dma_bme
);
  localparam integer BMW  = DATA_LINES / 32;     // bytemap words (groups)
  localparam integer SWN  = DATA_LINES / 2048;   // summary words (64 bit each)
  localparam integer SWB  = $clog2(SWN);
  localparam [AW-1:0] BM_BASE = DATA_LINES * 2;  // bytemap start, 32-byte word address
`ifndef SYNTHESIS
  initial if (DATA_LINES % 2048 != 0 || DATA_LINES > (1 << LBITS) || DATA_LINES * 2 + BMW > (1 << AW))
    $fatal(1, "scn2: bad parameters (DATA_LINES multiple of 2048, <= 2^LBITS; data + bytemap must fit in 2^AW words)");
`endif

  // ------------------------------------------------------------------ registers
  reg [23:0] kwrites = 0; reg [31:0] x = 32'h1; reg [8:0] runlen = 9'd1; reg wmode = 0;
  reg [31:0] frames = 0, nwrites = 0, lines_sent = 0, groups_sent = 0, clocks = 0, run = 0, anomalies = 0;

  localparam [5:0] IDLE=0, P_DRAW=1, P_W0=2, P_W1=3, P_MARK=4, P_NEXT=5, P_END=6, P_DONE=7,
                   F_WR=8, F_SR=9, F_SRW=10, F_SW=11,
                   I_SUM=12, I_BM=13, I_WAIT=14,
                   S_SUMRD=15, S_SUMCHK=16, S_BIT=17, S_BMWAIT=18, S_LINES=19, S_LDRAIN=20, S_CLR=21, S_NEXTBIT=22,
                   S_FGRP=23, S_FREAD=24, S_FDRAIN=25, S_END=26, S_EFLUSH=27, S_WAITRING=28, S_SUMNEXT=29;
  // v38 timing: one-hot state (st[NAME] is a single flop). fret holds the one-hot return state.
  localparam integer NS = 30;
  function [NS-1:0] oh(input [5:0] s); begin oh = {{(NS-1){1'b0}}, 1'b1} << s; end endfunction
  reg [NS-1:0] st = 1, fret = 1;                  // 1 = oh(IDLE)
  wire busy = !st[IDLE];
  // v38 timing: an accepted register write is acted on one cycle later (wr_q/wa_q/wd_q). wr_err is still decided
  // in the write cycle from the same state, so the response is unchanged. The bridge spaces writes by many cycles;
  // a write in the cycle right after another one is rejected (except disarm / rp) as a guard.
  reg wr_q = 0; reg [7:0] wa_q = 0; reg [31:0] wd_q = 0;

  // ring / DMA configuration
  reg [19:0] ring_base = 0; reg [4:0] ring_log2 = 5'd12; reg dma_en = 0; reg [31:0] host_rp = 0;
  wire ring_idle; wire [31:0] ring_wp, ring_ops; wire [15:0] ring_viol;
  wire dma_cfg_w = wa == 8'h40 || wa == 8'h44;
  wire cmd_w = wa == 8'h18;
  wire sync_cmd = cmd_w && (wd == 2 || wd == 3);
  wire known_w = wa == 8'h08 || wa == 8'h0c || wa == 8'h10 || wa == 8'h14 || cmd_w || dma_cfg_w || wa == 8'h48 || wa == 8'h50;
  assign wr_err = !known_w
               || ((busy || wr_q) && !(wa == 8'h48 && !wd[0]) && wa != 8'h50)
               || (cmd_w && (wd == 0 || wd > 4))
               || (cmd_w && !ddr_ready)
               || (wa == 8'h0c && wd == 0)
               || (wa == 8'h10 && (wd == 0 || wd > 256))
               || (sync_cmd && !(dma_en && dma_bme))
               || (dma_cfg_w && dma_en)
               || (wa == 8'h40 && wd[11:0] != 0)
               || (wa == 8'h44 && (wd < 12 || wd > 24));

  // ------------------------------------------------------------------ helpers
  function [31:0] xs(input [31:0] v); reg [31:0] t; begin t = v ^ (v << 13); t = t ^ (t >> 17); xs = t ^ (t << 5); end endfunction
  wire [31:0] x1 = xs(x);
  function [255:0] gen(input [31:0] v, input [23:0] line, input half);
    integer i; reg [31:0] r;
    begin
      for (i = 0; i < 8; i = i + 1) begin
        r = (v << (4*i)) | (v >> (32 - 4*i));
        gen[32*i +: 32] = r ^ {8'h5a + i[7:0] + {7'd0, half}, line};
      end
    end
  endfunction
  function [5:0] lsb64(input [63:0] v); integer i; begin lsb64 = 0; for (i = 63; i >= 0; i = i - 1) if (v[i]) lsb64 = i[5:0]; end endfunction
  function [4:0] lsb32(input [31:0] v); integer i; begin lsb32 = 0; for (i = 31; i >= 0; i = i - 1) if (v[i]) lsb32 = i[4:0]; end endfunction

  // ------------------------------------------------------------------ write engine (cmd, then data)
  reg wq_valid = 0; reg [AW-1:0] wq_addr = 0; reg [255:0] wq_data = 0; reg [31:0] wq_we = 0;
  reg [1:0] wst = 0; reg [AW-1:0] w_addr = 0; reg [255:0] w_data = 0; reg [31:0] w_we = 0;
  wire wq_fire = wq_valid && wst == 0;
  // read issue
  reg rq_valid = 0, rq_fwd = 0; reg [AW-1:0] rq_addr = 0;   // rq_fwd: data goes to the output stream
  reg [6:0] reserved = 0;                       // read commands issued and not yet popped from the FIFO
  wire rq_ok = wst == 0 && !wq_valid && reserved < 7'd64;
  assign p_cmd_valid = wst == 1 || (rq_valid && rq_ok);
  assign p_cmd_we    = wst == 1;
  assign p_cmd_addr  = wst == 1 ? w_addr : rq_addr;
  assign p_wdata_valid = wst == 2;
  assign p_wdata_data  = w_data;
  assign p_wdata_we    = w_we;
  wire rq_fire = rq_valid && rq_ok && p_cmd_ready;

  // read data FIFO (credits guarantee room, so rdata is always accepted)
  // v38 timing: registered head (first-word-fall-through). The LUTRAM read and the per-byte mask get their own
  // cycle; the consumers below see only flops (fhead/fmask/fhv). Capacity is unchanged: reserved <= 64 bounds
  // RAM + head together, so the RAM (64 entries) never overflows.
  reg [255:0] fifo [0:63]; reg [5:0] fwp = 0, frp = 0; reg [6:0] rcnt = 0;
  assign p_rdata_ready = 1'b1;
  reg [255:0] fhead = 0; reg [31:0] fmask = 0; reg fhv = 0;
  wire [255:0] fram = fifo[frp];
  wire fpush = p_rdata_valid;
  reg fpop_c;                                     // combinational pop request (below), consumes the head
  wire fload = rcnt != 0 && (!fhv || fpop_c);
  reg [31:0] fram_mask; integer fm;
  always @* for (fm = 0; fm < 32; fm = fm + 1) fram_mask[fm] = fram[8*fm +: 8] != 0;

  // output stream to the ring
  reg hdr_v = 0; reg [63:0] hdr_d = 0; reg [1:0] fb = 0; reg [7:0] fwd_left = 0;
  wire o_ready;
  wire fwd_v = !hdr_v && fwd_left != 0 && fhv;
  wire o_valid = hdr_v || fwd_v;
  wire [63:0] o_data = hdr_v ? hdr_d : fhead[64*fb +: 64];
  wire fwd_fire = fwd_v && o_ready;
  wire bm_take = st[S_BMWAIT] && fhv && fwd_left == 0;
  always @* fpop_c = (fwd_fire && fb == 2'd3) || bm_take;

  reg ring_flush = 0;
  scn2_ring ring (
    .clk(clk), .reset(reset), .s_valid(o_valid), .s_ready(o_ready), .s_data(o_data), .flush(ring_flush), .idle(ring_idle),
    .base(ring_base), .size_log2(ring_log2), .en(dma_en), .bme(dma_bme), .rp(host_rp),
    .wp(ring_wp), .ops(ring_ops), .viol(ring_viol),
    .dma_valid(dma_valid), .dma_ready(dma_ready), .dma_first(dma_first), .dma_last(dma_last),
    .dma_adr(dma_adr), .dma_len(dma_len), .dma_dat(dma_dat));

  // ------------------------------------------------------------------ summary RAM (one read, one write port)
  reg [63:0] summ [0:SWN-1]; reg [63:0] sum_q = 0; integer k;
  initial for (k = 0; k < SWN; k = k + 1) summ[k] = 0;
  reg [SWB-1:0] sum_ra = 0, sum_wa = 0; reg sum_re = 0, sum_we = 0; reg [63:0] sum_wd = 0;
  always @(posedge clk) begin
    if (sum_re) sum_q <= summ[sum_ra];
    if (sum_we) summ[sum_wa] <= sum_wd;
  end

  // ------------------------------------------------------------------ state
  reg [23:0] left = 0, line = 0; reg [8:0] rleft = 0;
  reg pend_v = 0; reg [23:0] pend_g = 0; reg [31:0] pend_m = 0;   // pending (combined) bytemap mark
  reg [SWB-1:0] si = 0; reg [63:0] bits = 0; reg [5:0] bsel = 0; reg [31:0] grp = 0;
  reg [31:0] lmask = 0; reg [4:0] lsel = 0; reg lhalf = 0;
  reg [6:0] fk = 0;
  reg [31:0] mask_c; integer m;
  always @* mask_c = fmask;
  wire [23:0] g_of_line = line >> 5;
  wire [23:0] line_next = (line + 1 == DATA_LINES) ? 24'd0 : line + 24'd1;

  always @(posedge clk) begin
    sum_re <= 0; sum_we <= 0; ring_flush <= 0;
    // FIFO bookkeeping
    if (fpush) begin fifo[fwp] <= p_rdata_data; fwp <= fwp + 1; end
    if (fload) begin fhead <= fram; fmask <= fram_mask; frp <= frp + 1; end
    if (fload) fhv <= 1; else if (fpop_c) fhv <= 0;
    rcnt <= rcnt + {6'd0, fpush} - {6'd0, fload};
    reserved <= reserved + {6'd0, rq_fire} - {6'd0, fpop_c};
    if (fwd_fire) fb <= fb + 1;
    fwd_left <= fwd_left + {7'd0, rq_fire && rq_fwd} - {7'd0, fwd_fire && fb == 2'd3};
    if (hdr_v && o_ready) hdr_v <= 0;
    // write engine
    case (wst)
      2'd0: if (wq_valid) begin w_addr <= wq_addr; w_data <= wq_data; w_we <= wq_we; wq_valid <= 0; wst <= 1; end
      2'd1: if (p_cmd_ready) wst <= 2;
      2'd2: if (p_wdata_ready) wst <= 0;
      default: wst <= 0;
    endcase
    if (rq_fire) rq_valid <= 0;
    if (busy) run <= run + 1;
    wr_q <= wr && !wr_err && !reset; wa_q <= wa; wd_q <= wd;

    if (reset) begin
      st <= oh(IDLE); wst <= 0; wq_valid <= 0; rq_valid <= 0; hdr_v <= 0; dma_en <= 0;
      fwp <= 0; frp <= 0; rcnt <= 0; fhv <= 0; reserved <= 0; fwd_left <= 0; fb <= 0; pend_v <= 0;
    end else begin
      if (wr && wa == 8'h48 && !wd[0]) dma_en <= 0;
      if (wr_q && wa_q == 8'h50) host_rp <= wd_q;
      (* parallel_case *) case (1'b1)
        st[IDLE]: if (wr_q) begin
          case (wa_q)
            8'h08: kwrites <= wd_q[23:0];
            8'h0c: x <= wd_q;
            8'h10: runlen <= wd_q[8:0];
            8'h14: wmode <= wd_q[0];
            8'h40: ring_base <= wd_q[31:12];
            8'h44: ring_log2 <= wd_q[4:0];
            8'h48: if (wd_q[0]) begin dma_en <= 1; host_rp <= 0; end
            8'h18: begin
              run <= 1;
              case (wd_q[2:0])
                3'd1: begin left <= kwrites; st <= oh((kwrites == 0) ? P_DONE : P_DRAW); end
                3'd2: begin lines_sent <= 0; groups_sent <= 0; si <= 0; st <= oh(S_SUMRD); end
                3'd3: begin lines_sent <= 0; groups_sent <= 0; grp <= 0; st <= oh(S_FGRP); end
                default: begin si <= 0; grp <= 0; st <= oh(I_SUM); end
              endcase
            end
            default: ;
          endcase
        end
        // ---------------- producer
        st[P_DRAW]: begin
          x <= x1;
          if (x1[LBITS-1:0] < DATA_LINES) begin line <= x1[LBITS-1:0]; rleft <= runlen; st <= oh(P_W0); end
        end
        st[P_W0]: if (!wq_valid && wst == 0) begin
          wq_valid <= 1;
          if (!wmode) begin wq_addr <= {line, 1'b0}; wq_data <= gen(x, line, 1'b0); wq_we <= 32'hffffffff; st <= oh(P_W1); end
          else begin
            wq_addr <= {line, x[2]}; wq_data <= gen(x, line, 1'b0); wq_we <= 32'h000000ff << {x[1:0], 3'b000}; st <= oh(P_MARK);
          end
        end
        st[P_W1]: if (!wq_valid && wst == 0) begin
          wq_valid <= 1; wq_addr <= {line, 1'b1}; wq_data <= gen(x, line, 1'b1); wq_we <= 32'hffffffff; st <= oh(P_MARK);
        end
        st[P_MARK]: begin
          if (pend_v && pend_g == g_of_line) begin pend_m <= pend_m | (32'd1 << line[4:0]); st <= oh(P_NEXT); end
          else if (pend_v) begin fret <= oh(P_MARK); st <= oh(F_WR); end      // flush the old mark, then come back
          else begin pend_v <= 1; pend_g <= g_of_line; pend_m <= 32'd1 << line[4:0]; st <= oh(P_NEXT); end
        end
        st[P_NEXT]: begin
          nwrites <= nwrites + 1; x <= x1; line <= line_next;
          if (left == 1) st <= oh(P_END);
          else begin left <= left - 1; rleft <= rleft - 1; st <= oh((rleft == 1) ? P_DRAW : P_W0); end
        end
        st[P_END]: if (pend_v) begin fret <= oh(P_END); st <= oh(F_WR); end
               else if (wst == 0 && !wq_valid) st <= oh(P_DONE);
        st[P_DONE]: begin frames <= frames + 1; clocks <= run + 1; st <= oh(IDLE); end
        // flush the pending mark: masked 0xFF write to the bytemap, then set the summary bit
        st[F_WR]: if (!wq_valid && wst == 0) begin
          wq_valid <= 1; wq_addr <= BM_BASE + pend_g; wq_data <= {256{1'b1}}; wq_we <= pend_m; st <= oh(F_SR);
        end
        st[F_SR]:  begin sum_ra <= pend_g[SWB+5:6]; sum_re <= 1; st <= oh(F_SRW); end
        st[F_SRW]: st <= oh(F_SW);
        st[F_SW]:  begin sum_wa <= pend_g[SWB+5:6]; sum_wd <= sum_q | (64'd1 << pend_g[5:0]); sum_we <= 1; pend_v <= 0; st <= fret; end
        // ---------------- INIT: zero summary, then every bytemap word
        st[I_SUM]: begin sum_wa <= si; sum_wd <= 0; sum_we <= 1; si <= si + 1; if (si == SWN - 1) st <= oh(I_BM); end
        st[I_BM]: if (!wq_valid && wst == 0) begin
          wq_valid <= 1; wq_addr <= BM_BASE + grp; wq_data <= 0; wq_we <= 32'hffffffff;
          grp <= grp + 1; if (grp == BMW - 1) st <= oh(I_WAIT);
        end
        st[I_WAIT]: if (!wq_valid && wst == 0) begin clocks <= run + 1; st <= oh(IDLE); end
        // ---------------- DELTA sync
        st[S_SUMRD]:  begin sum_ra <= si; sum_re <= 1; st <= oh(S_SUMCHK); end
        st[S_SUMCHK]: if (!sum_re) begin
          if (sum_q == 0) st <= oh(S_SUMNEXT);
          else begin bits <= sum_q; st <= oh(S_BIT); end
        end
        st[S_SUMNEXT]: begin if (si == SWN - 1) st <= oh(S_END); else begin si <= si + 1; st <= oh(S_SUMRD); end end
        st[S_BIT]: if (!rq_valid) begin
          bsel <= lsb64(bits); grp <= {si, lsb64(bits)};
          rq_valid <= 1; rq_fwd <= 0; rq_addr <= BM_BASE + {si, lsb64(bits)}; st <= oh(S_BMWAIT);
        end
        st[S_BMWAIT]: if (bm_take) begin
          if (mask_c == 0) begin anomalies <= anomalies + 1; st <= oh(S_CLR); end
          else begin hdr_v <= 1; hdr_d <= {mask_c, grp}; lmask <= mask_c; lhalf <= 0; groups_sent <= groups_sent + 1; st <= oh(S_LINES); end
        end
        st[S_LINES]: if (lmask == 0) st <= oh(S_LDRAIN);
                 else if (!rq_valid) begin
                   rq_valid <= 1; rq_fwd <= 1; rq_addr <= {grp[23:0], lsb32(lmask), lhalf};
                   if (lhalf) begin lmask <= lmask & ~(32'd1 << lsb32(lmask)); lines_sent <= lines_sent + 1; end
                   lhalf <= !lhalf;
                 end
        st[S_LDRAIN]: if (!rq_valid && fwd_left == 0 && reserved == 0 && !hdr_v) st <= oh(S_CLR);
        st[S_CLR]: if (!wq_valid && wst == 0) begin
          wq_valid <= 1; wq_addr <= BM_BASE + grp; wq_data <= 0; wq_we <= 32'hffffffff; st <= oh(S_NEXTBIT);
        end
        st[S_NEXTBIT]: begin
          if ((bits & ~(64'd1 << bsel)) == 0) begin sum_wa <= si; sum_wd <= 0; sum_we <= 1; bits <= 0; st <= oh(S_SUMNEXT); end
          else begin bits <= bits & ~(64'd1 << bsel); st <= oh(S_BIT); end
        end
        // ---------------- FULL sync
        st[S_FGRP]: if (!hdr_v) begin hdr_v <= 1; hdr_d <= {32'hffffffff, grp}; groups_sent <= groups_sent + 1; fk <= 0; st <= oh(S_FREAD); end
        st[S_FREAD]: if (fk == 7'd64) st <= oh(S_FDRAIN);
                 else if (!rq_valid) begin rq_valid <= 1; rq_fwd <= 1; rq_addr <= {grp[23:0], fk[5:0]}; fk <= fk + 1; if (fk[0]) lines_sent <= lines_sent + 1; end
        st[S_FDRAIN]: if (!rq_valid && fwd_left == 0 && reserved == 0 && !hdr_v) begin
          if (grp == BMW - 1) st <= oh(S_END); else begin grp <= grp + 1; st <= oh(S_FGRP); end
        end
        // ---------------- END record, flush the ring, wait until it is idle
        st[S_END]: if (!hdr_v && wst == 0 && !wq_valid) begin hdr_v <= 1; hdr_d <= {ring_ops + 32'd1, 32'hffffffff}; st <= oh(S_EFLUSH); end
        st[S_EFLUSH]: if (!hdr_v) begin ring_flush <= 1; st <= oh(S_WAITRING); end
        st[S_WAITRING]: if (!ring_flush && ring_idle) begin clocks <= run + 1; st <= oh(IDLE); end
        default: st <= oh(IDLE);
      endcase
    end
  end

  // ------------------------------------------------------------------ register reads (valid next cycle)
  reg [7:0] ra_q = 0;
  always @(posedge clk) ra_q <= ra;
  always @* begin
    case (ra_q)
      8'h00: rdata = 32'h324e4353;
      8'h04: rdata = {27'd0, ddr_ready, ring_idle, dma_bme, dma_en, busy};
      8'h08: rdata = {8'd0, kwrites};
      8'h0c: rdata = x;
      8'h10: rdata = {23'd0, runlen};
      8'h14: rdata = {31'd0, wmode};
      8'h1c: rdata = frames;
      8'h20: rdata = nwrites;
      8'h24: rdata = lines_sent;
      8'h28: rdata = groups_sent;
      8'h2c: rdata = clocks;
      8'h30: rdata = anomalies;
      8'h40: rdata = {ring_base, 12'd0};
      8'h44: rdata = {27'd0, ring_log2};
      8'h48: rdata = {31'd0, dma_en};
      8'h4c: rdata = {ring_viol, 14'd0, dma_bme, dma_en};
      8'h50: rdata = host_rp;
      8'h54: rdata = ring_wp;
      8'h58: rdata = ring_ops;
      default: rdata = 0;
    endcase
  end
endmodule

// Ring writer: packs the 64-bit stream into bursts of at most 128 bytes (never across a 128-byte boundary, so
// never across 4 KiB; always an even number of DWORDs), waits for host credit, and writes a status beat
// {ops, wp} after every 4 KiB of data, before waiting for credit, and at every flush.
module scn2_ring (
  input clk, input reset,
  input s_valid, output s_ready, input [63:0] s_data, input flush, output idle,
  input [19:0] base, input [4:0] size_log2, input en, input bme, input [31:0] rp,
  output reg [31:0] wp = 0, output reg [31:0] ops = 0, output reg [15:0] viol = 0,
  output dma_valid, input dma_ready, output dma_first, output dma_last,
  output [31:0] dma_adr, output [9:0] dma_len, output [63:0] dma_dat
);
  localparam R_FILL = 0, R_SEND = 1, R_STAT = 2;
  reg [1:0] st = R_FILL;
  reg [63:0] buf_ [0:15]; reg [4:0] nb = 0; reg [3:0] beat = 0; reg sending = 0;
  reg flush_req = 0, stat_pending = 0, flush_stat = 0; reg [31:0] since = 0, stat_wp = 0;
  reg en_q = 0;
  wire [31:0] size = 32'd1 << size_log2;
  wire [4:0] cap = 5'd16 - {1'b0, wp[6:3]};                 // beats up to the next 128-byte boundary
  wire full = nb == cap;
  wire [31:0] used = wp - rp;
  wire space_ok = {1'b0, used} + {28'd0, nb, 3'b000} <= {1'b0, size};
  wire fence_ok = en && bme;
  wire burst_ready = nb != 0 && (full || flush_req);
  assign s_ready = st == R_FILL && !full && !flush_req;
  assign idle = st == R_FILL && nb == 0 && !flush_req && !stat_pending;
  wire [31:0] off = wp & (size - 1);
  assign dma_valid = (st == R_SEND || st == R_STAT) && (sending || fence_ok);
  assign dma_first = st == R_STAT ? 1'b1 : beat == 0;
  assign dma_last  = st == R_STAT ? 1'b1 : beat == nb - 1;
  assign dma_adr   = {base, 12'd0} + (st == R_STAT ? size : off);
  assign dma_len   = st == R_STAT ? 10'd2 : {4'd0, nb, 1'b0};
  assign dma_dat   = st == R_STAT ? {flush_stat ? ops + 32'd1 : ops, wp} : buf_[beat];
  always @(posedge clk) begin
    en_q <= en;
    if (reset) begin st <= R_FILL; nb <= 0; sending <= 0; flush_req <= 0; stat_pending <= 0; end
    else begin
      if (en && !en_q) begin wp <= 0; since <= 0; stat_wp <= 0; end       // arming starts a fresh ring
      if (flush) flush_req <= 1;
      case (st)
        R_FILL: begin
          if (s_valid && s_ready) begin buf_[nb[3:0]] <= s_data; nb <= nb + 1; end
          if (burst_ready) begin
            if (!fence_ok) st <= R_SEND;                                  // dropped below, counted
            else if (space_ok) begin beat <= 0; st <= R_SEND; end
            else if (stat_wp != wp) st <= R_STAT;                          // tell the host before waiting
          end else if (flush_req && nb == 0) begin flush_stat <= 1; st <= R_STAT; end
          else if (stat_pending) st <= R_STAT;
        end
        R_SEND: begin
          if (!sending && !fence_ok) begin
            viol <= viol + 1; wp <= wp + {24'd0, nb, 3'b000}; nb <= 0; st <= R_FILL;
          end else if (dma_ready) begin
            if (dma_last) begin
              sending <= 0; wp <= wp + {24'd0, nb, 3'b000}; nb <= 0; st <= R_FILL;
              if (since + {24'd0, nb, 3'b000} >= 32'd4096) begin since <= 0; stat_pending <= 1; end
              else since <= since + {24'd0, nb, 3'b000};
            end else begin sending <= 1; beat <= beat + 1; end
          end
        end
        R_STAT: begin
          if (!sending && !fence_ok) begin
            viol <= viol + 1; stat_pending <= 0; stat_wp <= wp;
            if (flush_stat) begin flush_stat <= 0; flush_req <= 0; ops <= ops + 1; end
            st <= R_FILL;
          end else if (dma_ready) begin
            stat_pending <= 0; stat_wp <= wp; sending <= 0;
            if (flush_stat) begin flush_stat <= 0; flush_req <= 0; ops <= ops + 1; end
            st <= R_FILL;
          end
        end
        default: st <= R_FILL;
      endcase
    end
  end
endmodule
