// edgephy_bridge: glue between the Fishball TX path and the edgephy_ds HLS core (edge PHY,
// EuroDOCSIS downstream, docs/EDGEPHY.md). Derived from edgeqam/hdl/dvbt_bridge.v.
//
// d_clk domain (util_ad9361_divclk, one sample per request):
//   axi_ad9361_dac_dma m_axis --> [en=0] util_ad9361_dac_upack s_axis (unchanged IQ path)
//                             --> [en=1] frame FIFO --> edgephy_ds ts_in (s_clk)
//   axi_ad9361_dac_fifo din   <-- [en=0] upack outputs (unchanged)
//                             <-- [en=1] IQ FIFO <-- edgephy_ds iq_out
// Time base: tick = 64-bit sample counter (counter_timestamp, ADC sample strobe, d_clk).
//   T0 = tick at which the first core sample is handed to the DAC FIFO; the core never stops
//   once started (null packets), so core sample n goes to the DAC at tick T0 + n.
// Control / status through the DAC GPIO registers (axi_ad9361 0x790240BC / 0x790240B8):
//   gpio_out bit 0: Tezuka (unused here), bit 1: edge PHY enable (0 -> 1 restarts the core,
//            its AXI-Lite registers are reset too: write them after enabling),
//            bits 5:2: status select for gpio_in
//   gpio_in : sel 0 T0[31:0], 1 T0[63:32] (valid once started), 2 {started, 15'b0, DAC underflow
//            samples[15:0]}, 3 tick[31:0], 4 tick[63:32] (snapshot taken when sel goes to 3),
//            5 magic 0x45504859 ("EPHY": this bitstream)
`timescale 1ns/1ps

module edgephy_bridge (
  (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 s_clk CLK" *)
  (* X_INTERFACE_PARAMETER = "ASSOCIATED_RESET s_resetn" *)
  input             s_clk,
  input             s_resetn,
  input      [31:0] gpio_out,
  output reg [31:0] gpio_in,

  output reg        hls_rst_n,     // bridge-internal enable (the HLS core itself is not reset)
  output     [31:0] ts_data,
  output            ts_valid,
  input             ts_ready,
  input      [31:0] iq_data,
  input             iq_user,       // first sample of group 0 after a core (re)start
  input             iq_valid,
  output            iq_ready,

  (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 d_clk CLK" *)
  input             d_clk,
  input      [63:0] tick,
  input      [63:0] dma_data,
  input             dma_valid,
  output            dma_ready,
  output     [63:0] up_data,
  output            up_valid,
  input             up_ready,

  input             dac_req,
  input      [15:0] in_d0,
  input      [15:0] in_d1,
  input      [15:0] in_d2,
  input      [15:0] in_d3,
  input             in_valid,
  output reg [15:0] dac_d0,
  output reg [15:0] dac_d1,
  output reg [15:0] dac_d2,
  output reg [15:0] dac_d3,
  output reg        dac_valid
);

  // ---------------------------------------------------------------- s_clk control
  reg en_s = 1'b0;
  always @(posedge s_clk) begin
    en_s <= s_resetn & gpio_out[1];
    hls_rst_n <= s_resetn & en_s;
  end

  (* ASYNC_REG = "TRUE" *) reg [1:0] en_d_m = 2'b0;
  wire en_d = en_d_m[1];
  always @(posedge d_clk) en_d_m <= {en_d_m[0], en_s};

  // ---------------------------------------------------------------- frame FIFO d_clk -> s_clk
  wire        tsf_full, tsf_empty, tsf_wr_busy, tsf_rd_busy;
  wire [63:0] tsf_dout;
  wire        tsf_wr = en_d & dma_valid & ~tsf_full & ~tsf_wr_busy;
  reg         half = 1'b0;
  wire        tsf_rd = ts_valid & ts_ready & half;

  xpm_fifo_async #(
    .FIFO_MEMORY_TYPE("block"), .FIFO_WRITE_DEPTH(1024), .WRITE_DATA_WIDTH(64),
    .READ_DATA_WIDTH(64), .READ_MODE("fwft"), .FIFO_READ_LATENCY(0),
    .CDC_SYNC_STAGES(2), .RELATED_CLOCKS(0), .USE_ADV_FEATURES("0000"),
    .ECC_MODE("no_ecc"), .FULL_RESET_VALUE(1), .DOUT_RESET_VALUE("0"),
    .WAKEUP_TIME(0), .SIM_ASSERT_CHK(0)
  ) i_ts_fifo (
    .rst(~en_d), .wr_clk(d_clk), .wr_en(tsf_wr), .din(dma_data), .full(tsf_full),
    .wr_rst_busy(tsf_wr_busy), .rd_clk(s_clk), .rd_en(tsf_rd), .dout(tsf_dout),
    .empty(tsf_empty), .rd_rst_busy(tsf_rd_busy),
    .sleep(1'b0), .injectsbiterr(1'b0), .injectdbiterr(1'b0),
    .overflow(), .prog_full(), .wr_data_count(), .almost_full(), .wr_ack(),
    .underflow(), .prog_empty(), .rd_data_count(), .almost_empty(), .data_valid(),
    .sbiterr(), .dbiterr()
  );

  // 64 -> 32 bits, low half first (first byte in memory = bits 7:0). Framing (header, resync)
  // is done by the core.
  assign ts_valid = ~tsf_empty & ~tsf_rd_busy & hls_rst_n;
  assign ts_data = half ? tsf_dout[63:32] : tsf_dout[31:0];
  always @(posedge s_clk)
    if (!hls_rst_n)
      half <= 1'b0;
    else if (ts_valid & ts_ready)
      half <= ~half;

  assign dma_ready = en_d ? (~tsf_full & ~tsf_wr_busy) : up_ready;
  assign up_valid = en_d ? 1'b0 : dma_valid;
  assign up_data = dma_data;

  // ---------------------------------------------------------------- IQ FIFO s_clk -> d_clk
  // Until the core's group 0 marker (TUSER) has been seen after enabling, its samples are
  // discarded (the core keeps running); from the marker on they go to the FIFO, so that the
  // FIFO's first sample, and T0, is sample 0 of group 0. Software: enable, then start the core
  // or change its epoch.
  wire        iqf_full, iqf_empty, iqf_wr_busy, iqf_rd_busy;
  wire [31:0] iqf_dout;
  wire [11:0] iqf_rd_count;
  reg         started = 1'b0;
  reg         synced = 1'b0;
  wire        iqf_rd = en_d & started & dac_req & ~iqf_empty & ~iqf_rd_busy;
  wire        iq_take = synced | (hls_rst_n & iq_user);
  wire        iqf_can = ~iqf_full & ~iqf_wr_busy;
  assign iq_ready = iq_take ? (hls_rst_n & iqf_can) : 1'b1;
  wire        iqf_wr = iq_valid & iq_take & hls_rst_n & iqf_can;
  always @(posedge s_clk)
    if (!hls_rst_n)
      synced <= 1'b0;
    else if (iq_valid & iq_user & iqf_can)
      synced <= 1'b1;

  xpm_fifo_async #(
    .FIFO_MEMORY_TYPE("block"), .FIFO_WRITE_DEPTH(2048), .WRITE_DATA_WIDTH(32),
    .READ_DATA_WIDTH(32), .READ_MODE("fwft"), .FIFO_READ_LATENCY(0),
    .CDC_SYNC_STAGES(2), .RELATED_CLOCKS(0), .USE_ADV_FEATURES("0400"),
    .RD_DATA_COUNT_WIDTH(12), .ECC_MODE("no_ecc"), .FULL_RESET_VALUE(1),
    .DOUT_RESET_VALUE("0"), .WAKEUP_TIME(0), .SIM_ASSERT_CHK(0)
  ) i_iq_fifo (
    .rst(~hls_rst_n), .wr_clk(s_clk), .wr_en(iqf_wr), .din(iq_data),
    .full(iqf_full), .wr_rst_busy(iqf_wr_busy), .rd_clk(d_clk), .rd_en(iqf_rd),
    .dout(iqf_dout), .empty(iqf_empty), .rd_rst_busy(iqf_rd_busy),
    .rd_data_count(iqf_rd_count),
    .sleep(1'b0), .injectsbiterr(1'b0), .injectdbiterr(1'b0),
    .overflow(), .prog_full(), .wr_data_count(), .almost_full(), .wr_ack(),
    .underflow(), .prog_empty(), .almost_empty(), .data_valid(),
    .sbiterr(), .dbiterr()
  );

  // DAC side: wait for 1024 samples, then one sample per request (zero on underflow).
  // T0 = tick of the first request served (the counter and the requests share d_clk).
  reg [15:0] unf_cnt = 16'd0;
  reg [63:0] t0 = 64'd0;
  reg        first = 1'b1;
  always @(posedge d_clk) begin
    if (!en_d) begin
      started <= 1'b0;
      unf_cnt <= 16'd0;
      first <= 1'b1;
    end else begin
      if (iqf_rd_count >= 12'd1024 && !iqf_rd_busy)
        started <= 1'b1;
      if (iqf_rd && first) begin
        t0 <= tick;
        first <= 1'b0;
      end
      if (started & dac_req & (iqf_empty | iqf_rd_busy))
        unf_cnt <= unf_cnt + 1'b1;
    end
    if (en_d) begin
      dac_d0 <= iqf_rd ? iqf_dout[15:0] : 16'd0;
      dac_d1 <= iqf_rd ? iqf_dout[31:16] : 16'd0;
      dac_d2 <= 16'd0;
      dac_d3 <= 16'd0;
      dac_valid <= dac_req;
    end else begin
      dac_d0 <= in_d0;
      dac_d1 <= in_d1;
      dac_d2 <= in_d2;
      dac_d3 <= in_d3;
      dac_valid <= in_valid;
    end
  end

  // tick snapshot on request (toggle from s_clk), held stable for reading
  (* ASYNC_REG = "TRUE" *) reg [2:0] snap_m = 3'b0;
  reg        snap_req = 1'b0;
  reg [63:0] tick_snap = 64'd0;
  always @(posedge d_clk) begin
    snap_m <= {snap_m[1:0], snap_req};
    if (snap_m[2] != snap_m[1])
      tick_snap <= tick;
  end

  // underflow counter to s_clk (gray code)
  reg [15:0] unf_gray = 16'd0;
  always @(posedge d_clk) unf_gray <= unf_cnt ^ (unf_cnt >> 1);
  (* ASYNC_REG = "TRUE" *) reg [15:0] unf_gray_m1 = 16'd0, unf_gray_m2 = 16'd0;
  (* ASYNC_REG = "TRUE" *) reg [1:0] started_m = 2'b0;
  reg [15:0] unf_s;
  integer i;
  always @(posedge s_clk) begin
    unf_gray_m1 <= unf_gray;
    unf_gray_m2 <= unf_gray_m1;
    started_m <= {started_m[0], started & ~first};
    unf_s[15] = unf_gray_m2[15];
    for (i = 14; i >= 0; i = i - 1)
      unf_s[i] = unf_s[i + 1] ^ unf_gray_m2[i];
  end

  // ---------------------------------------------------------------- status (s_clk)
  // t0 and tick_snap are quasi-static when read (t0 written once before started_m is seen,
  // tick_snap a few d_clk after the request): false paths in edgephy_constr.xdc.
  reg [3:0] sel_d = 4'd0;
  always @(posedge s_clk) begin
    sel_d <= gpio_out[5:2];
    if (gpio_out[5:2] == 4'd3 && sel_d != 4'd3)
      snap_req <= ~snap_req;
    case (gpio_out[5:2])
      4'd0: gpio_in <= started_m[1] ? t0[31:0] : 32'd0;
      4'd1: gpio_in <= started_m[1] ? t0[63:32] : 32'd0;
      4'd2: gpio_in <= {started_m[1], 15'd0, unf_s};
      4'd3: gpio_in <= tick_snap[31:0];
      4'd4: gpio_in <= tick_snap[63:32];
      4'd5: gpio_in <= 32'h45504859;
      default: gpio_in <= 32'd0;
    endcase
  end

endmodule
