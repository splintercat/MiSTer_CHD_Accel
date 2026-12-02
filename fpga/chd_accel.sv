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
`ifdef USE_SDRAM_CHAINS
localparam bit CFG_USE_SDRAM_CHAINS = 1'b1;
`else
localparam bit CFG_USE_SDRAM_CHAINS = 1'b0;
assign {SDRAM_DQ, SDRAM_A, SDRAM_BA, SDRAM_CLK, SDRAM_CKE, SDRAM_DQML, SDRAM_DQMH, SDRAM_nWE, SDRAM_nCAS, SDRAM_nRAS, SDRAM_nCS} = 'Z;
`endif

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

assign VIDEO_ARX = 13'd4;
assign VIDEO_ARY = 13'd3;

///////// MiSTer OSD Configuration String /////////
`include "build_id.v"
localparam CONF_STR = {
	"CHDAccel;;",
	"-;",
	"-,Hardware CHD (Zstd) Accelerator;",
`ifdef USE_SDRAM_CHAINS
	"-,4-Lane SDRAM Zstd + LPC12 FLAC;",
`else
	"-,4-Lane Zstd + LPC12 FLAC + HDMI;",
`endif
	"-;",
	"P1,Rip Optical Disc;",
	"P1O[2:1],Rip Drive,MiSTer Auto,USB0,SD (fat);",
	"P1O[5],Eject After Rip,Off,On;",
	"P1O[7],Redump Lookup,On,Off;",
	"P1R[8],Start Disc Rip;",
	"P2,Convert CUE / ISO;",
	"P2O[10:9],Convert Source,MiSTer Auto,USB0,SD (fat);",
	"P2O[11],Recursive Scan,On,Off;",
	"P2O[6],Delete Originals,Off,On (Verified);",
	"P2R[12],Start Batch Convert;",
	"P3,Extract CHD -> CUE/ISO;",
	"P3O[17:16],Extract Source,MiSTer Auto,USB0,SD (fat);",
	"P3O[19:18],Extract Format,BIN+CUE,Split BIN,ISO (auto);",
	"P3O[20],Delete Source CHD,Off,On (Verified);",
	"P3R[21],Start CHD Extract;",
	"-;",
	"O[3],Audio Codec,FLAC (cdfl),Zstd (cdzs);",
	"O[4],Hunk Size,8 frames (std),4 frames (fast);",
	"O[24:22],Compression,High (L6),Fast (L3),Ultra SDRAM (Reload),Hybrid (ARM+FPGA),Archival (L12),Max (L19);",
	"O[29:25],Zstd Level,6 (Auto),1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19;",
	"O[13],Engine,FPGA Accel,ARM Software;",
	"-;",
	"R[14],Cancel Running Job;",
	"R[0],Reset Accelerator;",
	"J1,A,B,Select,Start;",
	"jn,A,B,Select,Start;",
	"v,0;",
	"V,v",`BUILD_DATE
};

wire         forced_scandoubler;
wire   [1:0] buttons;
wire [127:0] status;
wire  [31:0] joystick_0;
wire  [31:0] joystick_1;
wire  [15:0] joystick_l_analog_0;
wire  [10:0] ps2_key;

hps_io #(.CONF_STR(CONF_STR)) hps_io
(
	.clk_sys(clk_sys),
	.HPS_BUS(HPS_BUS),
	.EXT_BUS(),
	.gamma_bus(),

	.forced_scandoubler(forced_scandoubler),
	.buttons(buttons),
	.status(status),
	.status_in({status[127:32], osd_set_sys}),
	.status_set(status_set),
	.joystick_0(joystick_0),
	.joystick_1(joystick_1),
	.joystick_l_analog_0(joystick_l_analog_0),
	.ps2_key(ps2_key)
);

// Synchronize ARM -> FPGA OSD writeback (clk_accel -> clk_sys) into hps_io.status_set
wire [31:0] osd_set_val;
wire        osd_set_tgl;
(* altera_attribute = {"-name SYNCHRONIZER_IDENTIFICATION FORCED_IF_ASYNCHRONOUS"} *)
reg   [2:0] osd_tgl_sync = 3'b000;
reg  [31:0] osd_set_sys  = 32'd0;
reg         status_set   = 1'b0;
always @(posedge clk_sys) begin
	if (raw_reset) begin
		osd_tgl_sync <= 3'b000;
		status_set   <= 1'b0;
	end else begin
		osd_tgl_sync <= {osd_tgl_sync[1:0], osd_set_tgl};
		status_set   <= 1'b0;
		if (osd_tgl_sync[2] != osd_tgl_sync[1]) begin
			osd_set_sys <= osd_set_val;
			status_set  <= 1'b1;
		end
	end
end

// Decode PS/2 keyboard navigation keys from Main_MiSTer (works even when evdev is grabbed!)
reg       ps2_old_stb = 1'b0;
reg [6:0] kbd_nav     = 7'd0; // [0]=R, [1]=L, [2]=D, [3]=U, [4]=Enter/Space, [5]=Esc/BS, [6]=Q
always @(posedge clk_sys) begin
	if (raw_reset) begin
		ps2_old_stb <= ps2_key[10];
		kbd_nav     <= 7'd0;
	end else if (ps2_old_stb != ps2_key[10]) begin
		ps2_old_stb <= ps2_key[10];
		if (ps2_key[8]) begin
			// Extended keys (arrow keys + keypad Enter)
			case (ps2_key[7:0])
				8'h74: kbd_nav[0] <= ps2_key[9]; // Right
				8'h6B: kbd_nav[1] <= ps2_key[9]; // Left
				8'h72: kbd_nav[2] <= ps2_key[9]; // Down
				8'h75: kbd_nav[3] <= ps2_key[9]; // Up
				8'h5A: kbd_nav[4] <= ps2_key[9]; // Keypad Enter
				default: ;
			endcase
		end else begin
			case (ps2_key[7:0])
				8'h23: kbd_nav[0] <= ps2_key[9]; // D -> Right
				8'h1C: kbd_nav[1] <= ps2_key[9]; // A -> Left
				8'h1B: kbd_nav[2] <= ps2_key[9]; // S -> Down
				8'h1D: kbd_nav[3] <= ps2_key[9]; // W -> Up
				8'h5A,
				8'h29: kbd_nav[4] <= ps2_key[9]; // Enter / Space -> Select
				8'h76,
				8'h66: kbd_nav[5] <= ps2_key[9]; // Esc / Backspace -> Back
				8'h15: kbd_nav[6] <= ps2_key[9]; // Q -> Quit
				default: ;
			endcase
		end
	end
end

// Left analog stick digital thresholds (signed -127..+127)
wire signed [7:0] ana_x = joystick_l_analog_0[7:0];
wire signed [7:0] ana_y = joystick_l_analog_0[15:8];
wire ana_r = (ana_x >  8'sd64);
wire ana_l = (ana_x < -8'sd64);
wire ana_d = (ana_y >  8'sd64);
wire ana_u = (ana_y < -8'sd64);

// Unified 12-bit pad state forwarded into DDR3 mailbox (Main_MiSTer automatically
// mutes joystick_0 & ps2_key while the Core OSD menu is open — zero ghost inputs!)
wire [11:0] pad_state = {
	joystick_0[11:8] | joystick_1[11:8],
	joystick_0[7]    | joystick_1[7],
	joystick_0[6]    | joystick_1[6] | kbd_nav[6],
	joystick_0[5]    | joystick_1[5] | kbd_nav[5],
	joystick_0[4]    | joystick_1[4] | kbd_nav[4],
	joystick_0[3]    | joystick_1[3] | ana_u | kbd_nav[3],
	joystick_0[2]    | joystick_1[2] | ana_d | kbd_nav[2],
	joystick_0[1]    | joystick_1[1] | ana_l | kbd_nav[1],
	joystick_0[0]    | joystick_1[0] | ana_r | kbd_nav[0]
};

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

///////// Phase 3+ 4-Lane Zstd + SHA-1 + CRC16 + HDMI Text DMA Engine (100 MHz on f2h_sdram1) /////////
wire        cmd_activity;
wire        vram_wr_en;
wire  [9:0] vram_wr_addr;
wire [63:0] vram_wr_data;
wire        video_active;

assign DDRAM_CLK = clk_accel;

wire        sd_init_done;
wire        sd_ok;
wire        sd_req;
wire        sd_we;
wire [18:0] sd_addr;
wire [31:0] sd_wdata;
wire        sd_ack;
wire [31:0] sd_rdata;

`ifdef USE_SDRAM_CHAINS
sdram_ctrl #(
	.INIT_WAIT_CYCLES(16'd20000) // 200 us @ 100 MHz
) u_sdram_ctrl (
	.clk       (clk_accel),
	.reset     (accel_reset),
	.init_done (sd_init_done),
	.sdram_ok  (sd_ok),
	.req       (sd_req),
	.we        (sd_we),
	.addr      (sd_addr),
	.wdata     (sd_wdata),
	.ack       (sd_ack),
	.rdata     (sd_rdata),
	.SDRAM_DQ  (SDRAM_DQ),
	.SDRAM_A   (SDRAM_A),
	.SDRAM_BA  (SDRAM_BA),
	.SDRAM_CLK (SDRAM_CLK),
	.SDRAM_CKE (SDRAM_CKE),
	.SDRAM_DQML(SDRAM_DQML),
	.SDRAM_DQMH(SDRAM_DQMH),
	.SDRAM_nWE (SDRAM_nWE),
	.SDRAM_nCAS(SDRAM_nCAS),
	.SDRAM_nRAS(SDRAM_nRAS),
	.SDRAM_nCS (SDRAM_nCS)
);
`else
assign sd_init_done = 1'b1;
assign sd_ok        = 1'b0;
assign sd_ack       = 1'b0;
assign sd_rdata     = 32'd0;
`endif

chd_accel_dma #(
	.MAILBOX_WORD_BASE(29'h0600_0000), // Physical DDR3 0x3000_0000
	.VER_MAJ          (8'd1),
	.VER_MIN          (8'd9),
	.NUM_LANES        (4),
	.CAPS_FLAGS       (8'h7F),
	.POLL_INTERVAL    (16'd128),
	.USE_SDRAM_CHAINS (CFG_USE_SDRAM_CHAINS)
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

	.sd_init_done    (sd_init_done),
	.sd_ok           (sd_ok),
	.sd_req          (sd_req),
	.sd_we           (sd_we),
	.sd_addr         (sd_addr),
	.sd_wdata        (sd_wdata),
	.sd_ack          (sd_ack),
	.sd_rdata        (sd_rdata),

	.osd_status      (status[31:0]),
	.joy_state       (pad_state),
	.osd_set_val     (osd_set_val),
	.osd_set_tgl     (osd_set_tgl),
	.vram_wr_en      (vram_wr_en),
	.vram_wr_addr    (vram_wr_addr),
	.vram_wr_data    (vram_wr_data),
	.video_active    (video_active),

	.cmd_activity    (cmd_activity)
);

///////// 640x480 @ 59.5 Hz Hardware 80x30 HDMI/CRT Text & Status Display /////////
wire HBlank, HSync, VBlank, VSync, ce_pix;
wire [7:0] vid_r, vid_g, vid_b;

// Synchronize activity LED signal into clk_sys domain for LED_DISK
reg [1:0] act_sync = 2'b00;
always @(posedge clk_sys) act_sync <= {act_sync[0], cmd_activity};

status_video status_video
(
	.clk_vid     (clk_sys),
	.reset       (raw_reset),
	.activity    (cmd_activity),
	.video_active(video_active),
	.osd_status  (status[15:0]),

	.vram_wr_clk (clk_accel),
	.vram_wr_en  (vram_wr_en),
	.vram_wr_addr(vram_wr_addr),
	.vram_wr_data(vram_wr_data),

	.ce_pix      (ce_pix),
	.HBlank      (HBlank),
	.HSync       (HSync),
	.VBlank      (VBlank),
	.VSync       (VSync),
	.r           (vid_r),
	.g           (vid_g),
	.b           (vid_b)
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
