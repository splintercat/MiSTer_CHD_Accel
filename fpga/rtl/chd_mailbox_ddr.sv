//============================================================================
// chd_mailbox_ddr.sv
// Phase 0 DDR3 Control/Status Mailbox over MiSTer's 64-bit f2h_sdram1 port.
//
// Physical DDR3 Mailbox Base: 0x3000_0000 (word address 29'h0600_0000)
//   +0x00 (WORD 0, FPGA -> ARM): {VER_MAJ[7:0], VER_MIN[7:0], NUM_LANES[7:0], FLAGS[7:0], MAGIC[31:0]}
//                                MAGIC = 32'h4348445A ("CHDZ")
//   +0x08 (WORD 1, FPGA -> ARM): heartbeat_cnt[63:0] (100 MHz live cycle counter)
//   +0x10 (WORD 2, ARM -> FPGA): {cmd_seq[31:0], cmd_opcode[31:0]}
//   +0x18 (WORD 3, ARM -> FPGA): cmd_arg0[63:0]
//   +0x20 (WORD 4, FPGA -> ARM): {ack_seq[31:0], status_code[31:0]}
//   +0x28 (WORD 5, FPGA -> ARM): resp_val0[63:0]
//
// Phase 0 Opcodes:
//   0x0000_0000 : CMD_NOP       -> resp_val0 = 0, status = 0
//   0x0000_0001 : CMD_PING_XOR  -> resp_val0 = cmd_arg0 ^ 64'hCAFE_BABE_4348_445A
//   0x0000_0002 : CMD_ADD_ONE   -> resp_val0 = cmd_arg0 + 64'd1
//============================================================================

module chd_mailbox_ddr #(
	parameter [28:0] MAILBOX_WORD_BASE = 29'h0600_0000, // 0x3000_0000 >> 3
	parameter  [7:0] VER_MAJ           = 8'd0,
	parameter  [7:0] VER_MIN           = 8'd1,
	parameter  [7:0] NUM_LANES         = 8'd0,
	parameter  [7:0] CAPS_FLAGS        = 8'h01,         // bit 0: DDR3 mailbox active
	parameter [15:0] POLL_INTERVAL     = 16'd1024       // ~10.2 us @ 100 MHz
) (
	input             clk,
	input             reset,

	// Avalon-MM 64-bit Master (connected to MiSTer DDRAM_*)
	output reg [28:0] ddram_addr,
	output     [7:0]  ddram_burstcnt,
	input             ddram_busy,
	input      [63:0] ddram_dout,
	input             ddram_dout_ready,
	output reg        ddram_rd,
	output reg [63:0] ddram_din,
	output     [7:0]  ddram_be,
	output reg        ddram_we,

	output reg        cmd_activity
);

localparam [31:0] MAGIC_CHDZ     = 32'h4348_445A; // "CHDZ"
localparam [63:0] PING_XOR_MASK  = 64'hCAFE_BABE_4348_445A;
localparam [31:0] CMD_NOP        = 32'h0000_0000;
localparam [31:0] CMD_PING_XOR   = 32'h0000_0001;
localparam [31:0] CMD_ADD_ONE    = 32'h0000_0002;
localparam [31:0] STATUS_OK      = 32'h0000_0000;
localparam [31:0] STATUS_BAD_OP  = 32'hFFFF_FFFE;

localparam [63:0] WORD0_IDENT = {VER_MAJ, VER_MIN, NUM_LANES, CAPS_FLAGS, MAGIC_CHDZ};

assign ddram_burstcnt = 8'd1;
assign ddram_be       = 8'hFF;

// Free-running 100 MHz heartbeat counter
reg [63:0] cycle_cnt = 64'd0;
always @(posedge clk) begin
	if (reset) cycle_cnt <= 64'd0;
	else       cycle_cnt <= cycle_cnt + 64'd1;
end

// Activity LED stretcher (~0.1s pulse on each processed command)
reg [23:0] act_timer = 24'd0;

typedef enum logic [3:0] {
	S_INIT_CLR_CMD  = 4'd0,
	S_INIT_CLR_ACK  = 4'd1,
	S_INIT_CLR_RESP = 4'd2,
	S_INIT_WR_MAGIC = 4'd3,
	S_IDLE          = 4'd4,
	S_WR_MAGIC      = 4'd5,
	S_WR_HEARTBEAT  = 4'd6,
	S_RD_CMD_REQ    = 4'd7,
	S_RD_CMD_WAIT   = 4'd8,
	S_RD_ARG_REQ    = 4'd9,
	S_RD_ARG_WAIT   = 4'd10,
	S_EXEC_CMD      = 4'd11,
	S_WR_RESP       = 4'd12,
	S_WR_ACK        = 4'd13
} state_t;

state_t    state        = S_INIT_CLR_CMD;
reg [15:0] poll_cnt     = 16'd0;
reg [31:0] last_cmd_seq = 32'd0;
reg [31:0] cur_cmd_seq  = 32'd0;
reg [31:0] cur_opcode   = 32'd0;
reg [63:0] cur_arg0     = 64'd0;
reg [63:0] resp_val0    = 64'd0;
reg [31:0] resp_status  = 32'd0;

always @(posedge clk) begin
	if (reset) begin
		state        <= S_INIT_CLR_CMD;
		ddram_rd     <= 1'b0;
		ddram_we     <= 1'b0;
		ddram_addr   <= MAILBOX_WORD_BASE;
		ddram_din    <= 64'd0;
		poll_cnt     <= 16'd0;
		last_cmd_seq <= 32'd0;
		cur_cmd_seq  <= 32'd0;
		cur_opcode   <= 32'd0;
		cur_arg0     <= 64'd0;
		resp_val0    <= 64'd0;
		resp_status  <= 32'd0;
		act_timer    <= 24'd0;
		cmd_activity <= 1'b0;
	end else begin
		if (act_timer != 24'd0) begin
			act_timer    <= act_timer - 24'd1;
			cmd_activity <= 1'b1;
		end else begin
			cmd_activity <= 1'b0;
		end

		case (state)
			// -----------------------------------------------------------------
			// Startup sequence: zero stale DDR3 command/ack/resp, then publish MAGIC
			// -----------------------------------------------------------------
			S_INIT_CLR_CMD: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd2; // +0x10
					ddram_din  <= 64'd0;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_INIT_CLR_ACK;
				end
			end

			S_INIT_CLR_ACK: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd4; // +0x20
					ddram_din  <= 64'd0;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_INIT_CLR_RESP;
				end
			end

			S_INIT_CLR_RESP: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd5; // +0x28
					ddram_din  <= 64'd0;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_INIT_WR_MAGIC;
				end
			end

			S_INIT_WR_MAGIC: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd0; // +0x00
					ddram_din  <= WORD0_IDENT;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					poll_cnt   <= 16'd0;
					state      <= S_IDLE;
				end
			end

			// -----------------------------------------------------------------
			// Periodic heartbeat + doorbell poll (~10 us interval)
			// -----------------------------------------------------------------
			S_IDLE: begin
				if (poll_cnt >= POLL_INTERVAL) begin
					poll_cnt <= 16'd0;
					state    <= S_WR_MAGIC;
				end else begin
					poll_cnt <= poll_cnt + 16'd1;
				end
			end

			S_WR_MAGIC: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd0; // +0x00
					ddram_din  <= WORD0_IDENT;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_WR_HEARTBEAT;
				end
			end

			S_WR_HEARTBEAT: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd1; // +0x08
					ddram_din  <= cycle_cnt;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_RD_CMD_REQ;
				end
			end

			S_RD_CMD_REQ: begin
				if (!ddram_rd) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd2; // +0x10
					ddram_rd   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_rd   <= 1'b0;
					state      <= S_RD_CMD_WAIT;
				end
			end

			S_RD_CMD_WAIT: begin
				if (ddram_dout_ready) begin
					cur_opcode  <= ddram_dout[31:0];
					cur_cmd_seq <= ddram_dout[63:32];
					if (ddram_dout[63:32] != last_cmd_seq) begin
						state <= S_RD_ARG_REQ;
					end else begin
						state <= S_IDLE;
					end
				end
			end

			S_RD_ARG_REQ: begin
				if (!ddram_rd) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd3; // +0x18
					ddram_rd   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_rd   <= 1'b0;
					state      <= S_RD_ARG_WAIT;
				end
			end

			S_RD_ARG_WAIT: begin
				if (ddram_dout_ready) begin
					cur_arg0 <= ddram_dout;
					state    <= S_EXEC_CMD;
				end
			end

			S_EXEC_CMD: begin
				case (cur_opcode)
					CMD_NOP: begin
						resp_val0   <= 64'd0;
						resp_status <= STATUS_OK;
					end
					CMD_PING_XOR: begin
						resp_val0   <= cur_arg0 ^ PING_XOR_MASK;
						resp_status <= STATUS_OK;
					end
					CMD_ADD_ONE: begin
						resp_val0   <= cur_arg0 + 64'd1;
						resp_status <= STATUS_OK;
					end
					default: begin
						resp_val0   <= 64'd0;
						resp_status <= STATUS_BAD_OP;
					end
				endcase
				act_timer <= 24'h80_0000; // ~84 ms visual pulse
				state     <= S_WR_RESP;
			end

			// Write response payload BEFORE ack_seq for strict ARM visibility ordering
			S_WR_RESP: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd5; // +0x28
					ddram_din  <= resp_val0;
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we   <= 1'b0;
					state      <= S_WR_ACK;
				end
			end

			S_WR_ACK: begin
				if (!ddram_we) begin
					ddram_addr <= MAILBOX_WORD_BASE + 29'd4; // +0x20
					ddram_din  <= {cur_cmd_seq, resp_status};
					ddram_we   <= 1'b1;
				end else if (!ddram_busy) begin
					ddram_we     <= 1'b0;
					last_cmd_seq <= cur_cmd_seq;
					state        <= S_IDLE;
				end
			end

			default: state <= S_IDLE;
		endcase
	end
end

endmodule
