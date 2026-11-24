//============================================================================
// chd_accel.sv — MiSTer FPGA Utility Core Top (module emu)
// Phase 0: Linux Framebuffer (LFB) passthrough + 100 MHz DDR3 Control Mailbox
//============================================================================

module emu
(
	`include "sys/emu_ports.vh"
);

///////// Unused MiSTer Peripheral Defaults /////////
assign ADC_BUS  = 'Z;
assign USER_OUT = '1;
assign {UART_RTS, UART_TXD, UART_DTR} = 0;
assign {SD_SCK, SD_MOSI, SD_CS} = 'Z;
assign {SDRAM_DQ, SDRAM_A, SDRAM_BA, SDRAM_CLK, SDRAM_CKE, SDRAM_DQML, SDRAM_DQMH, SDRAM_nWE, SDRAM_nCAS, SDRAM_nRAS, SDRAM_nCS} = 'Z;

assign VGA_SL         = 2'b00;
assign VGA_F1         = 1'b0;
assign VGA_SCALER     = 1'b0;
assign VGA_DISABLE    = 1'b0;
assign HDMI_FREEZE    = 1'b0;
assign HDMI_BLACKOUT  = 1'b0;
assign HDMI_BOB_DEINT = 1'b0;

assign AUDIO_S   = 1'b0;
assign AUDIO_L   = 16'd0;
assign AUDIO_R   = 16'd0;
assign AUDIO_MIX = 2'b00;

assign LED_POWER = 2'b00;
assign BUTTONS   = 2'b00;

assign VIDEO_ARX = 13'd16;
assign VIDEO_ARY = 13'd9;

///////// MiSTer OSD Configuration String /////////
`include "build_id.v"
localparam CONF_STR = {
	"CHDAccel;;",
	"-;",
	"-,Hardware CHD (Zstd) Accelerator;",
	"-,4-Lane Zstd + SHA-1 + CRC16;",
	"-;",
	"R[0],Reset Accelerator;",
	"v,0;",
	"V,v",`BUILD_DATE
};

wire        forced_scandoubler;
wire  [1:0] buttons;
wire [127:0] status;

hps_io #(.CONF_STR(CONF_STR)) hps_io
(
	.clk_sys(clk_sys),
	.HPS_BUS(HPS_BUS),
	.EXT_BUS(),
	.gamma_bus(),

	.forced_scandoubler(forced_scandoubler),
	.buttons(buttons),
	.status(status)
);

///////// Clocks & Reset /////////
wire clk_sys;  // 20 MHz for hps_io + fallback video sync
pll pll
(
	.refclk(CLK_50M),
	.rst(1'b0),
	.outclk_0(clk_sys)
);

// 100 MHz HPS user0 clock provided by sysmem_lite via HPS_BUS[43]
wire clk_accel = HPS_BUS[43];

// Synchronize core reset cleanly into clk_accel domain
wire raw_reset = RESET | status[0] | buttons[1];
(* altera_attribute = {"-name SYNCHRONIZER_IDENTIFICATION FORCED_IF_ASYNCHRONOUS"} *)
reg [1:0] accel_rst_sync = 2'b11;
always @(posedge clk_accel) begin
	accel_rst_sync <= {accel_rst_sync[0], raw_reset};
end
wire accel_reset = accel_rst_sync[1];

///////// Phase 3 4-Lane Zstd + SHA-1 + CRC16 DDR3 DMA Engine (100 MHz on f2h_sdram1) /////////
wire cmd_activity;

assign DDRAM_CLK = clk_accel;

chd_accel_dma #(
	.MAILBOX_WORD_BASE(29'h0600_0000), // Physical DDR3 0x3000_0000
	.VER_MAJ          (8'd1),
	.VER_MIN          (8'd0),
	.NUM_LANES        (4),
	.CAPS_FLAGS       (8'h07),
	.POLL_INTERVAL    (16'd128)
) accel_dma (
	.clk             (clk_accel),
	.reset           (accel_reset),

	.ddram_addr      (DDRAM_ADDR),
	.ddram_burstcnt  (DDRAM_BURSTCNT),
	.ddram_busy      (DDRAM_BUSY),
	.ddram_dout      (DDRAM_DOUT),
	.ddram_dout_ready(DDRAM_DOUT_READY),
	.ddram_rd        (DDRAM_RD),
	.ddram_din       (DDRAM_DIN),
	.ddram_be        (DDRAM_BE),
	.ddram_we        (DDRAM_WE),

	.cmd_activity    (cmd_activity)
);

///////// Fallback Video Generator (Bypassed Automatically When LFB_EN = 1) /////////
wire HBlank, HSync, VBlank, VSync, ce_pix;
wire [7:0] vid_r, vid_g, vid_b;

// Synchronize activity LED signal into clk_sys domain for visual bar feedback
reg [1:0] act_sync = 2'b00;
always @(posedge clk_sys) act_sync <= {act_sync[0], cmd_activity};

status_video status_video
(
	.clk       (clk_sys),
	.reset     (raw_reset),
	.scandouble(forced_scandoubler),
	.activity  (act_sync[1]),

	.ce_pix    (ce_pix),
	.HBlank    (HBlank),
	.HSync     (HSync),
	.VBlank    (VBlank),
	.VSync     (VSync),
	.r         (vid_r),
	.g         (vid_g),
	.b         (vid_b)
);

assign CLK_VIDEO = clk_sys;
assign CE_PIXEL  = ce_pix;
assign VGA_DE    = ~(HBlank | VBlank);
assign VGA_HS    = HSync;
assign VGA_VS    = VSync;
assign VGA_R     = vid_r;
assign VGA_G     = vid_g;
assign VGA_B     = vid_b;

// Heartbeat LED_USER + Disk LED flash on DDR3 mailbox commands
reg [24:0] blink_cnt = 25'd0;
always @(posedge clk_sys) blink_cnt <= blink_cnt + 25'd1;

assign LED_USER = blink_cnt[24];
assign LED_DISK = {1'b1, act_sync[1]};

endmodule
