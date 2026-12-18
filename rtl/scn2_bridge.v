// Clock-domain bridge between the mailbox (sys, 40 MHz) and SCN2 (DDR3 user clock, 80 MHz).
//
// Registers: one request at a time, toggle handshake. The sys side holds the request fields stable until the
// acknowledge toggle returns, and the DDR side holds the result fields stable until the next request, so all
// multi-bit fields cross as quasi-static data behind a 2-flop synchronised toggle.
//
// DMA: SCN2 bursts cross through an asynchronous FIFO (gray pointers, 32 beats). The sys side is a second,
// independent fence, right in front of LitePCIe:
//   - it starts a burst only if DMA is armed (sys-side shadow), bus mastering is on, the burst is inside
//     [base, base + size + 4 KiB), its length is 2..32 DWORDs and even;
//   - a disarm request clears the shadow immediately, before it even reaches SCN2: from then on no new burst starts;
//   - it starts a burst only when ALL its beats are already in the FIFO, so a burst never pauses mid-packet;
//   - a refused burst is drained and counted (sys_viol).
module scn2_bridge (
  // ---- sys side
  input sclk, input sreset,
  input req, input disarm, input we, input [7:0] addr, input [31:0] wdata,
  output reg ack = 0, output reg err = 0, output reg [31:0] rdata = 0, output busy,
  output dma_valid, input dma_ready, output dma_first, output dma_last,
  output [31:0] dma_adr, output [9:0] dma_len, output [63:0] dma_dat, input dma_bme,
  output reg [15:0] sys_viol = 0, output dma_quiet,
  // ---- DDR side
  input dclk, input dreset,
  output reg d_wr = 0, output reg d_rd = 0, output [7:0] d_addr, output [31:0] d_wd, input d_wr_err, input [31:0] d_rdata,
  input d_dma_valid, output d_dma_ready, input d_dma_first, input d_dma_last,
  input [31:0] d_dma_adr, input [9:0] d_dma_len, input [63:0] d_dma_dat, output d_dma_bme
);
  // =============================== register handshake
  reg s_t = 0, s_pend = 0, s_we = 0; reg [7:0] s_addr = 0; reg [31:0] s_wd = 0;
  reg [2:0] s_ack_sync = 0;                      // [1:0] synchroniser, [2] previous
  reg d_ack_t = 0, d_err = 0; reg [31:0] d_res = 0;
  assign busy = s_pend;
  assign d_addr = s_addr; assign d_wd = s_wd;   // quasi-static while a request is in flight
  // sys-side DMA shadows (fence)
  reg [19:0] base_s = 0; reg [4:0] log2_s = 5'd12; reg en_s = 0;
  reg dis_since = 0;   // a disarm pulse arrived while this request was in flight: its late ack must not re-arm
  always @(posedge sclk) begin
    ack <= 0;
    s_ack_sync <= {s_ack_sync[1:0], d_ack_t};
    if (sreset) begin s_pend <= 0; en_s <= 0; dis_since <= 0; end
    else begin
      if (req && !s_pend) begin
        s_we <= we; s_addr <= addr; s_wd <= wdata; s_t <= ~s_t; s_pend <= 1; dis_since <= 0;
        if (we && addr == 8'h48 && !wdata[0]) en_s <= 0;       // disarm takes effect here, before SCN2 sees it
      end
      if (s_pend && (s_ack_sync[2] != s_ack_sync[1])) begin
        s_pend <= 0; ack <= 1; err <= d_err; rdata <= d_res;
        if (s_we && !d_err) case (s_addr)
          8'h40: base_s <= s_wd[31:12];
          8'h44: log2_s <= s_wd[4:0];
          8'h48: en_s <= s_wd[0] && !dis_since && !disarm;
          default: ;
        endcase
      end
      if (disarm) begin en_s <= 0; dis_since <= 1; end        // mailbox pulse on any disarm write (works with a dead bridge)
    end
  end
  reg [2:0] d_req_sync = 0; reg [1:0] d_st = 0;
  always @(posedge dclk) begin
    d_wr <= 0; d_rd <= 0;
    d_req_sync <= {d_req_sync[1:0], s_t};
    if (dreset) d_st <= 0;
    else case (d_st)
      2'd0: if (d_req_sync[2] != d_req_sync[1]) begin
              if (s_we) begin d_wr <= 1; d_st <= 1; end else begin d_rd <= 1; d_st <= 2; end
            end
      2'd1: begin d_err <= d_wr_err; d_res <= 0; d_ack_t <= ~d_ack_t; d_st <= 0; end   // d_wr is high in this cycle
      2'd2: begin d_err <= 0; d_res <= d_rdata; d_ack_t <= ~d_ack_t; d_st <= 0; end
      default: d_st <= 0;
    endcase
  end

  reg [1:0] bme_sync = 0;
  always @(posedge dclk) bme_sync <= {bme_sync[0], dma_bme};
  assign d_dma_bme = bme_sync[1];

  // =============================== DMA async FIFO (32 x 108)
  localparam W = 108, AB = 5;
  wire [W-1:0] f_in = {d_dma_first, d_dma_last, d_dma_adr, d_dma_len, d_dma_dat};
  wire f_full, f_empty; wire [W-1:0] f_out; wire [AB:0] f_count; reg f_pop;
  assign d_dma_ready = !f_full;
  scn2_afifo #(.W(W), .AB(AB)) fifo (
    .wclk(dclk), .wrst(dreset), .push(d_dma_valid && !f_full), .din(f_in), .full(f_full),
    .rclk(sclk), .rrst(sreset), .pop(f_pop), .dout(f_out), .empty(f_empty), .rcount(f_count));
  wire h_first = f_out[107], h_last = f_out[106];
  wire [31:0] h_adr = f_out[105:74]; wire [9:0] h_len = f_out[73:64]; wire [63:0] h_dat = f_out[63:0];

  // sys-side fence and burst gate
  localparam G_IDLE = 0, G_EMIT = 1, G_DROP = 2;
  reg [1:0] g = G_IDLE;
  wire [32:0] lo = {1'b0, base_s, 12'd0};
  wire [32:0] hi = lo + ({1'b0, 32'd1} << log2_s) + 33'd4096;
  wire [32:0] end_ = {1'b0, h_adr} + {21'd0, h_len, 2'b00};
  wire len_ok = h_len >= 10'd2 && h_len <= 10'd32 && !h_len[0];
  wire fence_ok = en_s && dma_bme && len_ok && {1'b0, h_adr} >= lo && end_ <= hi;
  wire whole = f_count >= {1'b0, h_len[5:1]};                // all beats of the head burst are here
  assign dma_valid = g == G_EMIT && !f_empty;
  assign dma_first = h_first; assign dma_last = h_last;
  assign dma_adr = h_adr; assign dma_len = h_len; assign dma_dat = h_dat;
  assign dma_quiet = g == G_IDLE && f_empty;
  always @* f_pop = (g == G_EMIT && !f_empty && dma_ready) || (g == G_DROP && !f_empty);
  always @(posedge sclk) begin
    if (sreset) g <= G_IDLE;
    else case (g)
      G_IDLE: if (!f_empty) begin
        if (!h_first) g <= G_DROP;                             // cannot happen; drain to resynchronise
        else if (!fence_ok) begin g <= G_DROP; sys_viol <= sys_viol + 1; end
        else if (whole) g <= G_EMIT;
      end
      G_EMIT: if (!f_empty && dma_ready && h_last) g <= G_IDLE;
      G_DROP: if (!f_empty && h_last) g <= G_IDLE;
      default: g <= G_IDLE;
    endcase
  end
endmodule

// Asynchronous FIFO, gray-code pointers, 2-flop synchronisers. rcount is the read side's (conservative) fill.
module scn2_afifo #(parameter W = 8, parameter AB = 4) (
  input wclk, input wrst, input push, input [W-1:0] din, output full,
  input rclk, input rrst, input pop, output [W-1:0] dout, output empty, output [AB:0] rcount
);
  reg [W-1:0] mem [0:(1 << AB) - 1];
  reg [AB:0] wb = 0, wg = 0, rb = 0, rg = 0;
  reg [AB:0] rg_w1 = 0, rg_w2 = 0, wg_r1 = 0, wg_r2 = 0;
  function [AB:0] g2b(input [AB:0] g); integer i; begin g2b[AB] = g[AB]; for (i = AB - 1; i >= 0; i = i - 1) g2b[i] = g2b[i + 1] ^ g[i]; end endfunction
  wire [AB:0] wb_n = wb + 1, rb_n = rb + 1;
  assign full = wg == {~rg_w2[AB:AB-1], rg_w2[AB-2:0]};
  assign empty = rg == wg_r2;
  assign dout = mem[rb[AB-1:0]];
  assign rcount = g2b(wg_r2) - rb;
  always @(posedge wclk) begin
    rg_w1 <= rg; rg_w2 <= rg_w1;
    if (wrst) begin wb <= 0; wg <= 0; end
    else if (push && !full) begin mem[wb[AB-1:0]] <= din; wb <= wb_n; wg <= wb_n ^ (wb_n >> 1); end
  end
  always @(posedge rclk) begin
    wg_r1 <= wg; wg_r2 <= wg_r1;
    if (rrst) begin rb <= 0; rg <= 0; end
    else if (pop && !empty) begin rb <= rb_n; rg <= rb_n ^ (rb_n >> 1); end
  end
endmodule
