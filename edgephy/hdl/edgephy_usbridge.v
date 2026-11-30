// edgephy_usbridge: glue between the Fishball RX path and the edgephy_us HLS core (edge PHY,
// EuroDOCSIS upstream, docs/EDGEPHY.md).
//
// d_clk domain (util_ad9361_divclk, one ADC sample per adc_valid, the strobe that also counts
// the tick): {tick, Q0, I0} of every sample --> async FIFO --> edgephy_us in_s (s_clk).
// s_clk: edgephy_us out_s (64-bit block words) --> async FIFO --> d_clk: axi_ad9361_adc_dma FIFO
// write port, one word per d_clk at most, the clock and pace the DMA had in the original design
// (fed from s_clk in 512-word bursts at 100 MHz, the RX DMA stalled the TX DMA within a second,
// and itself, 11/11). The DMA write port has no back pressure: with no transfer queued the DMA
// drops the words and the daemon resynchronizes on the block headers.
// Enable: DAC GPIO out bit 6 (0x790240BC; bits 1 and 5:2 belong to edgephy_bridge). Samples
// lost while disabled or on a FIFO overflow show as tick gaps, counted by the core.
`timescale 1ns/1ps

module edgephy_usbridge (
  (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 s_clk CLK" *)
  (* X_INTERFACE_PARAMETER = "ASSOCIATED_RESET s_resetn" *)
  input             s_clk,
  input             s_resetn,
  input      [31:0] gpio_out,

  (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 d_clk CLK" *)
  input             d_clk,
  input      [63:0] tick,
  input             adc_valid,
  input      [15:0] adc_i,
  input      [15:0] adc_q,

  output     [95:0] in_data,
  output            in_valid,
  input             in_ready,

  input      [63:0] out_data,
  input             out_valid,
  output            out_ready,

  // d_clk domain
  output            dma_wr_en,
  output     [63:0] dma_wr_din,
  output            dma_wr_sync
);

  reg en_s = 1'b0;
  always @(posedge s_clk) en_s <= s_resetn & gpio_out[6];

  (* ASYNC_REG = "TRUE" *) reg [1:0] en_d_m = 2'b0;
  wire en_d = en_d_m[1];
  always @(posedge d_clk) en_d_m <= {en_d_m[0], en_s};

  wire        f_full, f_empty, f_wr_busy, f_rd_busy;
  wire [95:0] f_dout;
  wire        f_wr = en_d & adc_valid & ~f_full & ~f_wr_busy;

  xpm_fifo_async #(
    .FIFO_MEMORY_TYPE("block"), .FIFO_WRITE_DEPTH(512), .WRITE_DATA_WIDTH(96),
    .READ_DATA_WIDTH(96), .READ_MODE("fwft"), .FIFO_READ_LATENCY(0),
    .CDC_SYNC_STAGES(2), .RELATED_CLOCKS(0), .USE_ADV_FEATURES("0000"),
    .ECC_MODE("no_ecc"), .FULL_RESET_VALUE(1), .DOUT_RESET_VALUE("0"),
    .WAKEUP_TIME(0), .SIM_ASSERT_CHK(0)
  ) i_adc_fifo (
    .rst(~en_d), .wr_clk(d_clk), .wr_en(f_wr), .din({tick, adc_q, adc_i}), .full(f_full),
    .wr_rst_busy(f_wr_busy), .rd_clk(s_clk), .rd_en(in_valid & in_ready), .dout(f_dout),
    .empty(f_empty), .rd_rst_busy(f_rd_busy),
    .sleep(1'b0), .injectsbiterr(1'b0), .injectdbiterr(1'b0),
    .overflow(), .prog_full(), .wr_data_count(), .almost_full(), .wr_ack(),
    .underflow(), .prog_empty(), .rd_data_count(), .almost_empty(), .data_valid(),
    .sbiterr(), .dbiterr()
  );

  assign in_valid = ~f_empty & ~f_rd_busy;
  assign in_data = f_dout;

  // ---------------------------------------------------------------- block words s_clk -> d_clk
  wire        o_full, o_empty, o_wr_busy, o_rd_busy;
  wire [63:0] o_dout;
  assign out_ready = ~o_full & ~o_wr_busy;
  wire        o_rd = ~o_empty & ~o_rd_busy;

  xpm_fifo_async #(
    .FIFO_MEMORY_TYPE("block"), .FIFO_WRITE_DEPTH(1024), .WRITE_DATA_WIDTH(64),
    .READ_DATA_WIDTH(64), .READ_MODE("fwft"), .FIFO_READ_LATENCY(0),
    .CDC_SYNC_STAGES(2), .RELATED_CLOCKS(0), .USE_ADV_FEATURES("0000"),
    .ECC_MODE("no_ecc"), .FULL_RESET_VALUE(1), .DOUT_RESET_VALUE("0"),
    .WAKEUP_TIME(0), .SIM_ASSERT_CHK(0)
  ) i_blk_fifo (
    .rst(~s_resetn), .wr_clk(s_clk), .wr_en(out_valid & out_ready), .din(out_data), .full(o_full),
    .wr_rst_busy(o_wr_busy), .rd_clk(d_clk), .rd_en(o_rd), .dout(o_dout),
    .empty(o_empty), .rd_rst_busy(o_rd_busy),
    .sleep(1'b0), .injectsbiterr(1'b0), .injectdbiterr(1'b0),
    .overflow(), .prog_full(), .wr_data_count(), .almost_full(), .wr_ack(),
    .underflow(), .prog_empty(), .rd_data_count(), .almost_empty(), .data_valid(),
    .sbiterr(), .dbiterr()
  );

  reg        dma_en_r = 1'b0;
  reg [63:0] dma_din_r = 64'd0;
  always @(posedge d_clk) begin
    dma_en_r <= o_rd;
    dma_din_r <= o_dout;
  end
  assign dma_wr_en = dma_en_r;
  assign dma_wr_din = dma_din_r;
  assign dma_wr_sync = 1'b1;

endmodule
