// New AXI-Lite control adapter. One command/result, engine-clock domain only.
// v34: offsets 0x400-0xFFF are forwarded to mcpu_scan (change-scan block); 0x000-0x3FF unchanged.
// v38 (1 GB image): SCN1 is replaced by SCN2 (DDR3 change filter) behind scn2_bridge. 0x400-0x4FB go to SCN2
// (offset - 0x400); the AXI response waits for the bridge acknowledge (watchdog below). 0x4FC reads
// {dma_quiet, bridge_dead, 6'd0, watchdog timeouts[7:0], sys-fence refused bursts[15:0]}. 0x500-0xFFF: error. 0x000-0x3FF (C11) unchanged.
module mcpu_axil_mailbox38(
 input clk,input reset,
 input [11:0] s_awaddr,input s_awvalid,output s_awready,
 input [31:0] s_wdata,input [3:0] s_wstrb,input s_wvalid,output s_wready,
 output reg [1:0] s_bresp=0,output reg s_bvalid=0,input s_bready,
 input [11:0] s_araddr,input s_arvalid,output s_arready,
 output reg [31:0] s_rdata=0,output reg [1:0] s_rresp=0,output reg s_rvalid=0,input s_rready,
 output reg cmd_valid=0,input cmd_ready,output [7:0] cmd_op,cmd_flags,
 output [127:0] cmd_args,input engine_done,input [7:0] engine_status,input [1263:0] engine_snapshot,
 output attention,
 // v36: SCN1 DMA request stream (to a write-only LitePCIe master port), same clock domain
 output reg s2_req=0,output reg s2_disarm=0,output reg s2_we=0,output reg [7:0] s2_addr=0,output reg [31:0] s2_wdata=0,
 input s2_ack,input s2_err,input [31:0] s2_rdata,input s2_busy,input [15:0] s2_sys_viol,input s2_dma_quiet);
 reg aw_full=0,w_full=0;reg [11:0] aw=0;reg [31:0] wd=0;reg [3:0] ws=0;
 reg [31:0] control=0;reg [127:0] arguments=0;
 reg busy=0,pending=0,discard=0;reg [31:0] seq=0;reg [7:0] result_status=0;reg [1279:0] result=0;
 reg s2_wp=0,s2_rp=0; // SCN2 write / read in flight (AXI response held until the bridge acknowledges)
 // Watchdog: a PCIe read must never wait on the DDR clock domain indefinitely (host completion timeout). If the
 // bridge has not acknowledged after 1024 clocks (25.6 us at 40 MHz; normal is ~10), the access completes with
 // SLVERR / 0xFFFFFFFF and the bridge is marked dead. While it is dead and still busy, SCN2 accesses fail at once
 // (no new request is issued, so its late acknowledge cannot be mistaken for a new one) and C11 is never blocked.
 reg [10:0] s2_wait=0;reg s2_dead=0;reg [7:0] s2_timeouts=0;
 // v38 timing (found on hardware): local reads are two-stage. The PCIe read address is registered (ra) and decoded
 // one clock later, so the result-window mux no longer sits on the same path as the PCIe address logic. The window
 // is indexed by address bits (0x100-0x19F -> word ra[7:2]), no subtractor. Register semantics are unchanged.
 reg rq=0;reg [11:0] ra=0;
 wire s2_inflight=s2_wp||s2_rp||s2_req||(s2_busy&&!s2_dead);
 assign s_awready=!reset&&!aw_full&&!s_bvalid&&!s2_wp;
 assign s_wready=!reset&&!w_full&&!s_bvalid&&!s2_wp;
 wire wr_now=aw_full&&w_full&&!s_bvalid&&!s2_wp&&!(aw>=12'h400&&s2_inflight);
 wire scan_w=wr_now&&aw>=12'h400&&aw<12'h4fc&&aw[1:0]==0&&ws==15;
 assign s_arready=!reset&&!s_rvalid&&!rq&&!s2_rp&&!s2_inflight&&!(aw_full&&w_full&&aw>=12'h400);
 wire scan_r=s_arvalid&&s_arready&&s_araddr>=12'h400&&s_araddr<12'h4fc&&s_araddr[1:0]==0;
 assign cmd_op=control[7:0];assign cmd_flags=control[15:8];assign cmd_args=arguments;
 assign attention=pending;
 function [31:0] merge(input [31:0] old_value,input [31:0] data,input [3:0] strobe);
 integer k;begin merge=old_value;for(k=0;k<4;k=k+1)if(strobe[k])merge[k*8+:8]=data[k*8+:8];end endfunction
 always @(posedge clk)begin
  cmd_valid<=0;s2_req<=0;s2_disarm<=0;
  if(reset)begin
   aw_full<=0;w_full<=0;s_bvalid<=0;s_rvalid<=0;pending<=0;s2_wp<=0;s2_rp<=0;rq<=0;
   // Transport reset cannot cancel a command already accepted by the engine.
   // Quarantine its completion before allowing another submission.
   busy<=busy&&!engine_done;discard<=busy&&!engine_done;
  end else begin
   if(engine_done&&busy)begin
    busy<=0;discard<=0;
    if(!discard)begin pending<=1;result_status<=engine_status;result<={16'd0,engine_snapshot};end
   end
   if(s_bvalid&&s_bready)s_bvalid<=0;
   if(s_rvalid&&s_rready)s_rvalid<=0;
   if(s_awvalid&&s_awready)begin aw<=s_awaddr;aw_full<=1;end
   if(s_wvalid&&s_wready)begin wd<=s_wdata;ws<=s_wstrb;w_full<=1;end
   if(s2_ack)begin
    if(s2_wp)begin s2_wp<=0;s_bvalid<=1;s_bresp<=s2_err?2'd2:2'd0;end
    if(s2_rp)begin s2_rp<=0;s_rvalid<=1;s_rdata<=s2_rdata;s_rresp<=s2_err?2'd2:2'd0;end
   end
   s2_wait<=(s2_wp||s2_rp)&&!s2_ack?s2_wait+1'd1:11'd0;
   if(s2_wait[10]&&(s2_wp||s2_rp)&&!s2_ack)begin
    s2_dead<=1;if(s2_timeouts!=8'hff)s2_timeouts<=s2_timeouts+1'd1;
    if(s2_wp)begin s2_wp<=0;s_bvalid<=1;s_bresp<=2;end
    if(s2_rp)begin s2_rp<=0;s_rvalid<=1;s_rdata<=32'hffffffff;s_rresp<=2;end
   end else if(s2_dead&&!s2_busy&&!s2_wp&&!s2_rp)s2_dead<=0;   // bridge finished the stale request
   if(scan_w&&aw==12'h448&&!wd[0])s2_disarm<=1;   // straight to the sys-side fence, even if the bridge is dead
   if(scan_w&&s2_dead)begin aw_full<=0;w_full<=0;s_bvalid<=1;s_bresp<=2;end
   else if(scan_w)begin aw_full<=0;w_full<=0;s2_wp<=1;s2_req<=1;s2_we<=1;s2_addr<=aw[7:0];s2_wdata<=wd;end
   else if(wr_now)begin
    aw_full<=0;w_full<=0;s_bvalid<=1;s_bresp<=0;
    if(aw[1:0]!=0)s_bresp<=2;
    else case(aw)
     12'h020:if(!busy&&!pending)control<=merge(control,wd,ws);else s_bresp<=2;
     12'h024,12'h028,12'h02c,12'h030:
      if(!busy&&!pending)arguments[(aw-12'h024)*8+:32]<=merge(arguments[(aw-12'h024)*8+:32],wd,ws);else s_bresp<=2;
     12'h034:if(!busy&&!pending&&cmd_ready&&ws==15)begin seq<=wd;cmd_valid<=1;busy<=1;end else s_bresp<=2;
     12'h038:if(pending&&ws==15&&wd==seq)pending<=0;else s_bresp<=2;
     default:s_bresp<=2;
    endcase
   end
   if(s_arvalid&&s_arready)begin
    if(scan_r&&s2_dead)begin s_rvalid<=1;s_rresp<=2;s_rdata<=32'hffffffff;end
    else if(scan_r)begin s2_rp<=1;s2_req<=1;s2_we<=0;s2_addr<=s_araddr[7:0];end
    else begin rq<=1;ra<=s_araddr;end                                  // local read: decode next clock
   end
   if(rq)begin
    rq<=0;s_rvalid<=1;s_rresp<=0;s_rdata<=0;
    if(ra[1:0]!=0)s_rresp<=2;
    else case(ra)
     12'h000:s_rdata<=32'h3150434d; // MCP1 little endian
     12'h004:s_rdata<=1;
     12'h008:s_rdata<={29'd0,cmd_ready,pending,busy};
     12'h00c:s_rdata<=seq;
     12'h010:s_rdata<={24'd0,result_status};
     12'h020:s_rdata<=control;
     12'h024:s_rdata<=arguments[31:0];
     12'h028:s_rdata<=arguments[63:32];
     12'h02c:s_rdata<=arguments[95:64];
     12'h030:s_rdata<=arguments[127:96];
     12'h4fc:s_rdata<={s2_dma_quiet,s2_dead,6'd0,s2_timeouts,s2_sys_viol};
     default:if(ra[11:8]==4'h1&&ra[7:0]<8'ha0&&pending)s_rdata<=result[{ra[7:2]+6'd1,5'd0}+:32];else s_rresp<=2;
    endcase
   end
  end
 end
endmodule
