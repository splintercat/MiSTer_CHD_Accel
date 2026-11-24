//============================================================================
// status_video.sv
// Minimal 20 MHz fallback video sync generator for chd_accel when LFB_EN = 0.
// When Main_MiSTer activates the Linux framebuffer (/dev/fb0) for Scripts,
// sys_top.v automatically switches HDMI/analog output to LFB.
//============================================================================

module status_video
(
	input             clk,
	input             reset,
	input             scandouble,
	input             activity,

	output reg        ce_pix,
	output reg        HBlank,
	output reg        HSync,
	output reg        VBlank,
	output reg        VSync,

	output reg  [7:0] r,
	output reg  [7:0] g,
	output reg  [7:0] b
);

reg  [9:0] hc = 10'd0;
reg  [9:0] vc = 10'd0;
reg [15:0] frame_cnt = 16'd0;

always @(posedge clk) begin
	if (scandouble) ce_pix <= 1'b1;
	else            ce_pix <= ~ce_pix;

	if (ce_pix) begin
		if (hc == 10'd637) begin
			hc <= 10'd0;
			if (vc >= (scandouble ? 10'd523 : 10'd261)) begin
				vc <= 10'd0;
				frame_cnt <= frame_cnt + 16'd1;
			end else begin
				vc <= vc + 10'd1;
			end
		end else begin
			hc <= hc + 10'd1;
		end
	end

	if (reset) begin
		frame_cnt <= 16'd0;
	end
end

always @(posedge clk) begin
	if (hc == 10'd529)      HBlank <= 1'b1;
	else if (hc == 10'd0)   HBlank <= 1'b0;

	if (hc == 10'd544) begin
		HSync <= 1'b1;
		if (vc == (scandouble ? 10'd490 : 10'd245))      VSync <= 1'b1;
		else if (vc == (scandouble ? 10'd496 : 10'd248)) VSync <= 1'b0;

		if (vc == (scandouble ? 10'd480 : 10'd240))      VBlank <= 1'b1;
		else if (vc == 10'd0)                            VBlank <= 1'b0;
	end

	if (hc == 10'd590) HSync <= 1'b0;
end

// Clean dark-slate status backdrop with a subtle animated bar
wire [9:0] bar_x = {frame_cnt[7:0], 2'b00};
wire in_bar = (vc[8:3] == (scandouble ? 6'd30 : 6'd15)) && (hc >= bar_x) && (hc < bar_x + 10'd48);

always @(posedge clk) begin
	if (HBlank || VBlank) begin
		r <= 8'd0;
		g <= 8'd0;
		b <= 8'd0;
	end else if (in_bar) begin
		r <= activity ? 8'h40 : 8'h20;
		g <= activity ? 8'hFF : 8'hC0;
		b <= 8'hFF;
	end else begin
		r <= 8'h08;
		g <= 8'h14 + {3'd0, vc[7:3]};
		b <= 8'h28 + {2'd0, vc[7:2]};
	end
end

endmodule
