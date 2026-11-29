// =============================================================================
// status_video.sv — 640x480 @ 59.5 Hz Hardware 80x30 Text & Color Display
//
// Driven by CLK_50M (50 MHz) with ce_pix toggling at 25.000 MHz (standard VGA
// 640x480 timing: 800x525 total). Scales cleanly to HDMI and VGA via MiSTer ascal.
//
// Two modes:
//   1) Power-on splash (video_active == 0): displays hardware core banner +
//      live MiSTer Core OSD option states + FPGA activity indicator.
//   2) Live 80x30 Text Console (video_active == 1): renders 2400 16-bit cells
//      from dual-clock `text_vram` updated via DDR3 DMA (`CMD_VIDEO_WRITE`).
//
// Cell format (16 bits):
//   [6:0]   : glyph index (0x20..0x7E ASCII, 0x01..0x0B progress/box glyphs)
//   [11:8]  : 4-bit foreground palette index
//   [15:12] : 4-bit background palette index
// =============================================================================
`timescale 1ns/1ps

module status_video (
    input  logic        clk_vid,       // 50 MHz (CLK_50M)
    input  logic        reset,
    input  logic        activity,
    input  logic        video_active,  // 1 once ARM writes a frame via CMD_VIDEO_WRITE
    input  logic [15:0] osd_status,    // MiSTer Core OSD switches status[15:0]

    // Dual-clock VRAM write port (100 MHz clk_accel domain)
    input  logic        vram_wr_clk,
    input  logic        vram_wr_en,
    input  logic [9:0]  vram_wr_addr,
    input  logic [63:0] vram_wr_data,

    output logic        ce_pix,
    output logic        HBlank,
    output logic        HSync,
    output logic        VBlank,
    output logic        VSync,
    output logic [7:0]  r,
    output logic [7:0]  g,
    output logic [7:0]  b
);

    // Synchronize slow control signals into clk_vid domain
    (* altera_attribute = {"-name SYNCHRONIZER_IDENTIFICATION FORCED_IF_ASYNCHRONOUS"} *)
    reg [1:0] vact_sync = 2'b00;
    (* altera_attribute = {"-name SYNCHRONIZER_IDENTIFICATION FORCED_IF_ASYNCHRONOUS"} *)
    reg [1:0] act_sync  = 2'b00;
    reg [15:0] osd_d1   = 16'd0;
    reg [15:0] osd_d2   = 16'd0;

    always_ff @(posedge clk_vid) begin
        vact_sync <= {vact_sync[0], video_active};
        act_sync  <= {act_sync[0], activity};
        osd_d1    <= osd_status;
        osd_d2    <= osd_d1;
    end
    wire vact_s = vact_sync[1];
    wire act_s  = act_sync[1];

    // =========================================================================
    // Standard 640x480 VGA Timing (25.000 MHz pixel clock via 50 MHz / 2)
    //   H: Active 0..639, FP 640..655, Sync 656..751, BP 752..799 (Total 800)
    //   V: Active 0..479, FP 480..489, Sync 490..491, BP 492..524 (Total 525)
    // =========================================================================
    reg [9:0] hc = 10'd0;
    reg [9:0] vc = 10'd0;
    reg       pix_phase = 1'b0;

    always_ff @(posedge clk_vid) begin
        if (reset) begin
            pix_phase <= 1'b0;
            hc        <= 10'd0;
            vc        <= 10'd0;
        end else begin
            pix_phase <= ~pix_phase;
            if (pix_phase) begin
                if (hc == 10'd799) begin
                    hc <= 10'd0;
                    if (vc == 10'd524) vc <= 10'd0;
                    else               vc <= vc + 10'd1;
                end else begin
                    hc <= hc + 10'd1;
                end
            end
        end
    end

    // Look ahead by 1 pixel (2 clk_vid cycles) to absorb VRAM (1) + Font ROM (1) pipeline
    /* verilator lint_off UNUSED */
    wire [9:0] hc_pre = (hc == 10'd799) ? 10'd0 : (hc + 10'd1);
    wire [9:0] vc_pre = (hc == 10'd799) ? ((vc == 10'd524) ? 10'd0 : (vc + 10'd1)) : vc;
    /* verilator lint_on UNUSED */

    wire [6:0] char_col = hc_pre[9:3]; // 0..79 in active area
    wire [4:0] char_row = vc_pre[8:4]; // 0..29 in active area
    wire [2:0] sub_x    = hc_pre[2:0]; // 0..7
    wire [3:0] sub_y    = vc_pre[3:0]; // 0..15

    // row * 80 + col = (row << 6) + (row << 4) + col
    wire [11:0] vram_rd_addr = ({1'b0, char_row, 6'd0}) + ({3'b0, char_row, 4'd0}) + {5'd0, char_col};
    wire [15:0] vram_rd_data;

    text_vram u_text_vram (
        .wr_clk  (vram_wr_clk),
        .wr_en   (vram_wr_en),
        .wr_addr (vram_wr_addr),
        .wr_data (vram_wr_data),
        .rd_clk  (clk_vid),
        .rd_addr (vram_rd_addr),
        .rd_data (vram_rd_data)
    );

    // =========================================================================
    // Built-In Hardware Splash Screen (shown before ARM writes first frame)
    // =========================================================================
    /* verilator lint_off UNUSED */
    function automatic logic [15:0] splash_cell(
        input logic [4:0] row,
        input logic [6:0] col,
        input logic [15:0] osd,
        input logic act
    );
    /* verilator lint_on UNUSED */
        logic [7:0] ch;
        logic [3:0] fg;
        logic [3:0] bg;
        ch = 8'h20;
        fg = 4'd7;  // light gray
        bg = 4'd0;  // dark slate navy

        // Top & bottom double horizontal divider bars
        if ((row == 5'd2 || row == 5'd6 || row == 5'd18 || row == 5'd26) &&
            col >= 7'd6 && col <= 7'd73) begin
            ch = 8'h04; // double horizontal bar
            fg = 4'd14; // bright cyan
        end

        // Row 4: Title Banner
        if (row == 5'd4) begin
            fg = 4'd14; // bright cyan
            case (col)
                7'd20: ch = "M"; 7'd21: ch = "i"; 7'd22: ch = "S"; 7'd23: ch = "T";
                7'd24: ch = "e"; 7'd25: ch = "r"; 7'd26: ch = " "; 7'd27: ch = "F";
                7'd28: ch = "P"; 7'd29: ch = "G"; 7'd30: ch = "A"; 7'd31: ch = " ";
                7'd32: ch = "C"; 7'd33: ch = "H"; 7'd34: ch = "D"; 7'd35: ch = " ";
                7'd36: ch = "("; 7'd37: ch = "c"; 7'd38: ch = "d"; 7'd39: ch = "z";
                7'd40: ch = "s"; 7'd41: ch = ")"; 7'd42: ch = " "; 7'd43: ch = "A";
                7'd44: ch = "c"; 7'd45: ch = "c"; 7'd46: ch = "e"; 7'd47: ch = "l";
                7'd48: ch = "e"; 7'd49: ch = "r"; 7'd50: ch = "a"; 7'd51: ch = "t";
                7'd52: ch = "o"; 7'd53: ch = "r"; 7'd54: ch = " "; 7'd55: ch = "v";
                7'd56: ch = "1"; 7'd57: ch = "."; 7'd58: ch = "5";
                default: ;
            endcase
        end

        // Row 8: Hardware specs
        if (row == 5'd8) begin
            fg = 4'd15; // bright white
            case (col)
                7'd10: ch = "H"; 7'd11: ch = "a"; 7'd12: ch = "r"; 7'd13: ch = "d";
                7'd14: ch = "w"; 7'd15: ch = "a"; 7'd16: ch = "r"; 7'd17: ch = "e";
                7'd18: ch = " "; 7'd19: ch = ":"; 7'd20: ch = " "; 7'd21: ch = "4";
                7'd22: ch = "-"; 7'd23: ch = "L"; 7'd24: ch = "a"; 7'd25: ch = "n";
                7'd26: ch = "e"; 7'd27: ch = " "; 7'd28: ch = "Z"; 7'd29: ch = "s";
                7'd30: ch = "t"; 7'd31: ch = "d"; 7'd32: ch = " "; 7'd33: ch = "+";
                7'd34: ch = " "; 7'd35: ch = "H"; 7'd36: ch = "W"; 7'd37: ch = " ";
                7'd38: ch = "S"; 7'd39: ch = "H"; 7'd40: ch = "A"; 7'd41: ch = "-";
                7'd42: ch = "1"; 7'd43: ch = "/"; 7'd44: ch = "C"; 7'd45: ch = "R";
                7'd46: ch = "C"; 7'd47: ch = "1"; 7'd48: ch = "6"; 7'd49: ch = " ";
                7'd50: ch = "@"; 7'd51: ch = " "; 7'd52: ch = "1"; 7'd53: ch = "0";
                7'd54: ch = "0"; 7'd55: ch = " "; 7'd56: ch = "M"; 7'd57: ch = "H";
                7'd58: ch = "z";
                default: ;
            endcase
        end

        // Row 10: FPGA Status
        if (row == 5'd10) begin
            fg = (col >= 7'd21 && col <= 7'd26) ? (act ? 4'd10 : 4'd11) : 4'd7;
            case (col)
                7'd10: ch = "S"; 7'd11: ch = "t"; 7'd12: ch = "a"; 7'd13: ch = "t";
                7'd14: ch = "u"; 7'd15: ch = "s"; 7'd16: ch = " "; 7'd17: ch = " ";
                7'd18: ch = " "; 7'd19: ch = ":"; 7'd20: ch = " ";
                7'd21: ch = act ? "A" : "R"; 7'd22: ch = act ? "C" : "E";
                7'd23: ch = act ? "T" : "A"; 7'd24: ch = act ? "I" : "D";
                7'd25: ch = act ? "V" : "Y"; 7'd26: ch = act ? "E" : " ";
                7'd28: ch = act ? " " : "("; 7'd29: ch = act ? " " : "w"; 7'd30: ch = act ? " " : "a";
                7'd31: ch = act ? " " : "i"; 7'd32: ch = act ? " " : "t"; 7'd33: ch = act ? " " : "i";
                7'd34: ch = act ? " " : "n"; 7'd35: ch = act ? " " : "g"; 7'd36: ch = act ? " " : " ";
                7'd37: ch = act ? " " : "f"; 7'd38: ch = act ? " " : "o"; 7'd39: ch = act ? " " : "r";
                7'd40: ch = act ? " " : " "; 7'd41: ch = act ? " " : "A"; 7'd42: ch = act ? " " : "R";
                7'd43: ch = act ? " " : "M"; 7'd44: ch = act ? " " : " "; 7'd45: ch = act ? " " : "h";
                7'd46: ch = act ? " " : "o"; 7'd47: ch = act ? " " : "s"; 7'd48: ch = act ? " " : "t";
                7'd49: ch = act ? " " : ")";
                default: ;
            endcase
        end

        // Row 12: OSD Rip Drive (status[2:1])
        if (row == 5'd12) begin
            fg = (col >= 7'd21) ? 4'd11 : 4'd7;
            case (col)
                7'd10: ch = "R"; 7'd11: ch = "i"; 7'd12: ch = "p"; 7'd13: ch = " ";
                7'd14: ch = "D"; 7'd15: ch = "r"; 7'd16: ch = "i"; 7'd17: ch = "v";
                7'd18: ch = "e"; 7'd19: ch = ":"; 7'd20: ch = " ";
                7'd21: ch = (osd[2:1] == 2'd0) ? "A" : ((osd[2:1] == 2'd1) ? "U" : "S");
                7'd22: ch = (osd[2:1] == 2'd0) ? "u" : ((osd[2:1] == 2'd1) ? "S" : "D");
                7'd23: ch = (osd[2:1] == 2'd0) ? "t" : ((osd[2:1] == 2'd1) ? "B" : " ");
                7'd24: ch = (osd[2:1] == 2'd0) ? "o" : ((osd[2:1] == 2'd1) ? "0" : "(");
                7'd25: ch = (osd[2:1] == 2'd0) ? " " : ((osd[2:1] == 2'd1) ? " " : "f");
                7'd26: ch = (osd[2:1] == 2'd0) ? "(" : ((osd[2:1] == 2'd1) ? " " : "a");
                7'd27: ch = (osd[2:1] == 2'd0) ? "M" : ((osd[2:1] == 2'd1) ? " " : "t");
                7'd28: ch = (osd[2:1] == 2'd0) ? "i" : ((osd[2:1] == 2'd1) ? " " : ")");
                7'd29: ch = (osd[2:1] == 2'd0) ? "S" : " ";
                7'd30: ch = (osd[2:1] == 2'd0) ? "T" : " ";
                7'd31: ch = (osd[2:1] == 2'd0) ? "e" : " ";
                7'd32: ch = (osd[2:1] == 2'd0) ? "r" : " ";
                7'd33: ch = (osd[2:1] == 2'd0) ? ")" : " ";
                default: ;
            endcase
        end

        // Row 14: OSD Audio Codec (status[3]) & Hunk Size (status[4])
        if (row == 5'd14) begin
            fg = (col >= 7'd21) ? 4'd11 : 4'd7;
            case (col)
                7'd10: ch = "A"; 7'd11: ch = "u"; 7'd12: ch = "d"; 7'd13: ch = "i";
                7'd14: ch = "o"; 7'd15: ch = "/"; 7'd16: ch = "H"; 7'd17: ch = "n";
                7'd18: ch = "k"; 7'd19: ch = ":"; 7'd20: ch = " ";
                7'd21: ch = osd[3] ? "Z" : "F"; 7'd22: ch = osd[3] ? "s" : "L";
                7'd23: ch = osd[3] ? "t" : "A"; 7'd24: ch = osd[3] ? "d" : "C";
                7'd25: ch = " "; 7'd26: ch = "|"; 7'd27: ch = " ";
                7'd28: ch = osd[4] ? "4" : "8"; 7'd29: ch = " ";
                7'd30: ch = "f"; 7'd31: ch = "r"; 7'd32: ch = "a"; 7'd33: ch = "m";
                7'd34: ch = "e"; 7'd35: ch = "s";
                default: ;
            endcase
        end

        // Row 16: OSD Eject (status[5]) & Delete (status[6])
        if (row == 5'd16) begin
            fg = (col >= 7'd21) ? (osd[6] ? 4'd9 : 4'd11) : 4'd7;
            case (col)
                7'd10: ch = "E"; 7'd11: ch = "j"; 7'd12: ch = "e"; 7'd13: ch = "c";
                7'd14: ch = "t"; 7'd15: ch = "/"; 7'd16: ch = "D"; 7'd17: ch = "e";
                7'd18: ch = "l"; 7'd19: ch = ":"; 7'd20: ch = " ";
                7'd21: ch = "E"; 7'd22: ch = "j"; 7'd23: ch = "e"; 7'd24: ch = "c";
                7'd25: ch = "t"; 7'd26: ch = "=";
                7'd27: ch = osd[5] ? "O" : "O"; 7'd28: ch = osd[5] ? "N" : "F";
                7'd29: ch = osd[5] ? " " : "F"; 7'd30: ch = " ";
                7'd31: ch = "|"; 7'd32: ch = " ";
                7'd33: ch = "D"; 7'd34: ch = "e"; 7'd35: ch = "l"; 7'd36: ch = "=";
                7'd37: ch = osd[6] ? "O" : "O"; 7'd38: ch = osd[6] ? "N" : "F";
                7'd39: ch = osd[6] ? " " : "F";
                default: ;
            endcase
        end

        // Row 20: Scripts menu launch hint
        if (row == 5'd20) begin
            fg = (col >= 7'd21) ? 4'd10 : 4'd7; // label gray, Scripts hint bright green
            case (col)
                7'd10: ch = "L"; 7'd11: ch = "a"; 7'd12: ch = "u"; 7'd13: ch = "n";
                7'd14: ch = "c"; 7'd15: ch = "h"; 7'd16: ch = " "; 7'd17: ch = "U";
                7'd18: ch = "I"; 7'd19: ch = ":"; 7'd20: ch = " "; 7'd21: ch = "S";
                7'd22: ch = "c"; 7'd23: ch = "r"; 7'd24: ch = "i"; 7'd25: ch = "p";
                7'd26: ch = "t"; 7'd27: ch = "s"; 7'd28: ch = " "; 7'd29: ch = "-";
                7'd30: ch = ">"; 7'd31: ch = " "; 7'd32: ch = "c"; 7'd33: ch = "h";
                7'd34: ch = "d"; 7'd35: ch = "_"; 7'd36: ch = "c"; 7'd37: ch = "o";
                7'd38: ch = "n"; 7'd39: ch = "v"; 7'd40: ch = "e"; 7'd41: ch = "r";
                7'd42: ch = "t"; 7'd43: ch = "e"; 7'd44: ch = "r"; 7'd45: ch = " ";
                7'd46: ch = "o"; 7'd47: ch = "r"; 7'd48: ch = " "; 7'd49: ch = "c";
                7'd50: ch = "h"; 7'd51: ch = "d"; 7'd52: ch = "_"; 7'd53: ch = "r";
                7'd54: ch = "i"; 7'd55: ch = "p"; 7'd56: ch = "p"; 7'd57: ch = "e";
                7'd58: ch = "r";
                default: ;
            endcase
        end

        // Row 22: Direct _Utility watcher note
        if (row == 5'd22) begin
            fg = 4'd11; // bright yellow
            case (col)
                7'd10: ch = "D"; 7'd11: ch = "i"; 7'd12: ch = "r"; 7'd13: ch = "e";
                7'd14: ch = "c"; 7'd15: ch = "t"; 7'd16: ch = " "; 7'd17: ch = "_";
                7'd18: ch = "U"; 7'd19: ch = "t"; 7'd20: ch = "i"; 7'd21: ch = "l";
                7'd22: ch = "i"; 7'd23: ch = "t"; 7'd24: ch = "y"; 7'd25: ch = " ";
                7'd26: ch = "U"; 7'd27: ch = "I"; 7'd28: ch = " "; 7'd29: ch = "r";
                7'd30: ch = "e"; 7'd31: ch = "q"; 7'd32: ch = "u"; 7'd33: ch = "i";
                7'd34: ch = "r"; 7'd35: ch = "e"; 7'd36: ch = "s"; 7'd37: ch = " ";
                7'd38: ch = "w"; 7'd39: ch = "a"; 7'd40: ch = "t"; 7'd41: ch = "c";
                7'd42: ch = "h"; 7'd43: ch = "e"; 7'd44: ch = "r"; 7'd45: ch = " ";
                7'd46: ch = "("; 7'd47: ch = "r"; 7'd48: ch = "u"; 7'd49: ch = "n";
                7'd50: ch = " "; 7'd51: ch = "o"; 7'd52: ch = "n"; 7'd53: ch = "c";
                7'd54: ch = "e"; 7'd55: ch = " "; 7'd56: ch = "o"; 7'd57: ch = "v";
                7'd58: ch = "e"; 7'd59: ch = "r"; 7'd60: ch = " "; 7'd61: ch = "S";
                7'd62: ch = "S"; 7'd63: ch = "H"; 7'd64: ch = ")"; 7'd65: ch = ":";
                default: ;
            endcase
        end

        // Row 24: Watcher install command
        if (row == 5'd24) begin
            fg = 4'd15; // bright white
            case (col)
                7'd12: ch = "/"; 7'd13: ch = "m"; 7'd14: ch = "e"; 7'd15: ch = "d";
                7'd16: ch = "i"; 7'd17: ch = "a"; 7'd18: ch = "/"; 7'd19: ch = "f";
                7'd20: ch = "a"; 7'd21: ch = "t"; 7'd22: ch = "/"; 7'd23: ch = "S";
                7'd24: ch = "c"; 7'd25: ch = "r"; 7'd26: ch = "i"; 7'd27: ch = "p";
                7'd28: ch = "t"; 7'd29: ch = "s"; 7'd30: ch = "/"; 7'd31: ch = ".";
                7'd32: ch = "c"; 7'd33: ch = "h"; 7'd34: ch = "d"; 7'd35: ch = "_";
                7'd36: ch = "a"; 7'd37: ch = "c"; 7'd38: ch = "c"; 7'd39: ch = "e";
                7'd40: ch = "l"; 7'd41: ch = "/"; 7'd42: ch = "c"; 7'd43: ch = "h";
                7'd44: ch = "d"; 7'd45: ch = "_"; 7'd46: ch = "w"; 7'd47: ch = "a";
                7'd48: ch = "t"; 7'd49: ch = "c"; 7'd50: ch = "h"; 7'd51: ch = "e";
                7'd52: ch = "r"; 7'd53: ch = "."; 7'd54: ch = "s"; 7'd55: ch = "h";
                7'd56: ch = " "; 7'd57: ch = "-"; 7'd58: ch = "-"; 7'd59: ch = "i";
                7'd60: ch = "n"; 7'd61: ch = "s"; 7'd62: ch = "t"; 7'd63: ch = "a";
                7'd64: ch = "l"; 7'd65: ch = "l";
                default: ;
            endcase
        end

        return {bg, fg, ch};
    endfunction

    // =========================================================================
    // 16-Color Crisp Terminal Palette (Dark Slate Navy default bg = 0)
    // =========================================================================
    function automatic logic [23:0] pal_rgb(input logic [3:0] idx);
        case (idx)
            4'd0:  return 24'h0A1424; // Background: deep slate navy
            4'd1:  return 24'hC03030; // Dark Red
            4'd2:  return 24'h28B050; // Dark Green
            4'd3:  return 24'hC89828; // Dark Yellow
            4'd4:  return 24'h2458A8; // Dark Blue
            4'd5:  return 24'hA040A8; // Dark Magenta
            4'd6:  return 24'h2098A8; // Dark Cyan
            4'd7:  return 24'hC8D2DC; // Light Gray (default text)
            4'd8:  return 24'h485868; // Dark Gray (subtle dots/borders)
            4'd9:  return 24'hFF5858; // Bright Red
            4'd10: return 24'h50F080; // Bright Green
            4'd11: return 24'hFFE050; // Bright Yellow
            4'd12: return 24'h60A8FF; // Bright Blue
            4'd13: return 24'hF070FF; // Bright Magenta
            4'd14: return 24'h40E8FF; // Bright Cyan
            4'd15: return 24'hFFFFFF; // Pure White
        endcase
    endfunction

    // =========================================================================
    // 3-Stage Registered Pixel Pipeline (clk_vid = 50 MHz, 2x pixel rate)
    // =========================================================================
    reg [2:0] sub_x_d1, sub_x_d2;
    reg [3:0] sub_y_d1;
    reg [4:0] row_d1;
    reg [6:0] col_d1;
    reg [3:0] fg_d2, bg_d2;

    always_ff @(posedge clk_vid) begin
        // Stage 1: VRAM read completes -> select live VRAM or splash cell
        sub_x_d1 <= sub_x;
        sub_y_d1 <= sub_y;
        row_d1   <= char_row;
        col_d1   <= char_col;
    end

    /* verilator lint_off UNUSED */
    wire [15:0] cur_cell = vact_s ? vram_rd_data : splash_cell(row_d1, col_d1, osd_d2, act_s);
    /* verilator lint_on UNUSED */
    wire [10:0] font_addr = {cur_cell[6:0], sub_y_d1};
    wire  [7:0] font_bits;

    font8x16_rom u_font_rom (
        .clk  (clk_vid),
        .addr (font_addr),
        .data (font_bits)
    );

    always_ff @(posedge clk_vid) begin
        // Stage 2: Font ROM read completes -> align attributes & sub_x
        sub_x_d2 <= sub_x_d1;
        fg_d2    <= cur_cell[11:8];
        bg_d2    <= cur_cell[15:12];
    end

    // Sync & blanking aligned to exact pixel counter (hc, vc)
    wire in_active = (hc < 10'd640) && (vc < 10'd480);
    wire pix_on    = font_bits[3'd7 - sub_x_d2];
    wire [23:0] rgb_cur = pal_rgb(pix_on ? fg_d2 : bg_d2);

    always_ff @(posedge clk_vid) begin
        ce_pix <= pix_phase;
        HBlank <= (hc >= 10'd640);
        VBlank <= (vc >= 10'd480);
        HSync  <= (hc >= 10'd656) && (hc < 10'd752);
        VSync  <= (vc >= 10'd490) && (vc < 10'd492);

        if (in_active) begin
            r <= rgb_cur[23:16];
            g <= rgb_cur[15:8];
            b <= rgb_cur[7:0];
        end else begin
            r <= 8'd0;
            g <= 8'd0;
            b <= 8'd0;
        end
    end

endmodule
