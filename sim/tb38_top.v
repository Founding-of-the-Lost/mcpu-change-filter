// Integration test top: mailbox v38 (sys clock) -> scn2_bridge -> scn2 (DDR clock). The C11 engine is not
// instantiated; a fake engine (below) answers commands so the C11 register and result-window reads are tested.
module tb38_top #(parameter integer DATA_LINES = 63488, parameter integer LBITS = 16, parameter integer AW = 17) (
  input sclk, input sreset, input dclk, input dreset, input ddr_ready,
  // AXI-Lite (from the PCIe bridge)
  input [11:0] s_awaddr, input s_awvalid, output s_awready,
  input [31:0] s_wdata, input [3:0] s_wstrb, input s_wvalid, output s_wready,
  output [1:0] s_bresp, output s_bvalid, input s_bready,
  input [11:0] s_araddr, input s_arvalid, output s_arready,
  output [31:0] s_rdata, output [1:0] s_rresp, output s_rvalid, input s_rready,
  // DMA to LitePCIe (sys clock)
  output dma_valid, input dma_ready, output dma_first, output dma_last,
  output [31:0] dma_adr, output [9:0] dma_len, output [63:0] dma_dat, input dma_bme,
  // DDR3 native port (DDR clock)
  output p_cmd_valid, input p_cmd_ready, output p_cmd_we, output [AW-1:0] p_cmd_addr,
  output p_wdata_valid, input p_wdata_ready, output [255:0] p_wdata_data, output [31:0] p_wdata_we,
  input p_rdata_valid, output p_rdata_ready, input [255:0] p_rdata_data
);
  wire s2_req, s2_disarm, s2_we, s2_ack, s2_err, s2_busy, s2_quiet; wire [7:0] s2_addr; wire [31:0] s2_wdata, s2_rdata; wire [15:0] s2_viol;
  wire [7:0] cmd_op, cmd_flags; wire [127:0] cmd_args; wire cmd_valid, attention;
  // Fake C11 engine (v38 read-path test): answers each command 5 clocks later. Result word i (32 bit, i = 0..38,
  // word 39 = its low 16 bits) = args word (i % 4) ^ (i * 32'h9e3779b9) ^ {flags, op, 16'h0}; status = op ^ 8'h5a.
  reg [2:0] e_cnt = 0; reg e_busy = 0, e_done = 0; reg [127:0] e_args = 0; reg [7:0] e_op = 0, e_fl = 0;
  always @(posedge sclk) begin
    e_done <= 0;
    if (sreset) begin e_busy <= 0; e_cnt <= 0; end
    else if (cmd_valid) begin e_busy <= 1; e_cnt <= 0; e_args <= cmd_args; e_op <= cmd_op; e_fl <= cmd_flags; end
    else if (e_busy) begin e_cnt <= e_cnt + 1; if (e_cnt == 3'd4) begin e_busy <= 0; e_done <= 1; end end
  end
  reg [1279:0] e_snap; integer ei;
  always @* for (ei = 0; ei < 40; ei = ei + 1) e_snap[32*ei +: 32] = e_args[32*(ei % 4) +: 32] ^ (ei * 32'h9e3779b9) ^ {e_fl, e_op, 16'h0};
  mcpu_axil_mailbox38 mb (
    .clk(sclk), .reset(sreset),
    .s_awaddr(s_awaddr), .s_awvalid(s_awvalid), .s_awready(s_awready), .s_wdata(s_wdata), .s_wstrb(s_wstrb), .s_wvalid(s_wvalid), .s_wready(s_wready),
    .s_bresp(s_bresp), .s_bvalid(s_bvalid), .s_bready(s_bready), .s_araddr(s_araddr), .s_arvalid(s_arvalid), .s_arready(s_arready),
    .s_rdata(s_rdata), .s_rresp(s_rresp), .s_rvalid(s_rvalid), .s_rready(s_rready),
    .cmd_valid(cmd_valid), .cmd_ready(!e_busy), .cmd_op(cmd_op), .cmd_flags(cmd_flags), .cmd_args(cmd_args),
    .engine_done(e_done), .engine_status(e_op ^ 8'h5a), .engine_snapshot(e_snap[1263:0]), .attention(attention),
    .s2_req(s2_req), .s2_disarm(s2_disarm), .s2_we(s2_we), .s2_addr(s2_addr), .s2_wdata(s2_wdata),
    .s2_ack(s2_ack), .s2_err(s2_err), .s2_rdata(s2_rdata), .s2_busy(s2_busy), .s2_sys_viol(s2_viol), .s2_dma_quiet(s2_quiet));
  wire d_wr, d_rd, d_wr_err, d_bme; wire [7:0] d_addr; wire [31:0] d_wd, d_rdata;
  wire d_dv, d_dr, d_df, d_dl; wire [31:0] d_da; wire [9:0] d_dlen; wire [63:0] d_dd;
  scn2_bridge br (
    .sclk(sclk), .sreset(sreset), .req(s2_req), .disarm(s2_disarm), .we(s2_we), .addr(s2_addr), .wdata(s2_wdata),
    .ack(s2_ack), .err(s2_err), .rdata(s2_rdata), .busy(s2_busy),
    .dma_valid(dma_valid), .dma_ready(dma_ready), .dma_first(dma_first), .dma_last(dma_last),
    .dma_adr(dma_adr), .dma_len(dma_len), .dma_dat(dma_dat), .dma_bme(dma_bme), .sys_viol(s2_viol), .dma_quiet(s2_quiet),
    .dclk(dclk), .dreset(dreset), .d_wr(d_wr), .d_rd(d_rd), .d_addr(d_addr), .d_wd(d_wd), .d_wr_err(d_wr_err), .d_rdata(d_rdata),
    .d_dma_valid(d_dv), .d_dma_ready(d_dr), .d_dma_first(d_df), .d_dma_last(d_dl), .d_dma_adr(d_da), .d_dma_len(d_dlen), .d_dma_dat(d_dd), .d_dma_bme(d_bme));
  scn2 #(.DATA_LINES(DATA_LINES), .LBITS(LBITS), .AW(AW)) core (
    .clk(dclk), .reset(dreset), .ddr_ready(ddr_ready),
    .wr(d_wr), .wa(d_addr), .wd(d_wd), .wr_err(d_wr_err), .rd(d_rd), .ra(d_addr), .rdata(d_rdata),
    .p_cmd_valid(p_cmd_valid), .p_cmd_ready(p_cmd_ready), .p_cmd_we(p_cmd_we), .p_cmd_addr(p_cmd_addr),
    .p_wdata_valid(p_wdata_valid), .p_wdata_ready(p_wdata_ready), .p_wdata_data(p_wdata_data), .p_wdata_we(p_wdata_we),
    .p_rdata_valid(p_rdata_valid), .p_rdata_ready(p_rdata_ready), .p_rdata_data(p_rdata_data),
    .dma_valid(d_dv), .dma_ready(d_dr), .dma_first(d_df), .dma_last(d_dl), .dma_adr(d_da), .dma_len(d_dlen), .dma_dat(d_dd), .dma_bme(d_bme));
endmodule
