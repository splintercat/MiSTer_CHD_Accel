// =============================================================================
// sdram_chains_tb_top.sv — Verilator Integration Wrapper for SDRAM Hash Chains
// Connects sdram_ctrl + sdram_hash_arb + zstd_lane(USE_SDRAM_CHAINS=1) to C++
// behavioral 16-bit CAS=3 Burst-2 SDRAM chip model.
// =============================================================================
`timescale 1ns/1ps

module sdram_chains_tb_top (
    input  logic        clk,
    input  logic        reset,

    // Zstd Lane 0 interface
    input  logic        in_wr_en,
    input  logic [14:0] in_wr_addr,
    input  logic [7:0]  in_wr_data,
    input  logic        start,
    input  logic        high_comp,
    input  logic [14:0] in_len,
    output logic        busy,
    output logic        done,
    output logic [15:0] out_len,
    input  logic [14:0] out_rd_addr,
    output logic [7:0]  out_rd_data,

    // SDRAM status
    output logic        init_done,
    output logic        sdram_ok,
    output logic        sdram_ready,

    // Physical SDRAM pin interface to C++ behavioral chip model
    output logic        SDRAM_CLK,
    output logic        SDRAM_CKE,
    output logic [12:0] SDRAM_A,
    output logic [1:0]  SDRAM_BA,
    output logic        SDRAM_DQML,
    output logic        SDRAM_DQMH,
    output logic        SDRAM_nCS,
    output logic        SDRAM_nCAS,
    output logic        SDRAM_nRAS,
    output logic        SDRAM_nWE,
    output logic [15:0] sd_dq_from_ctrl,
    input  logic [15:0] sd_dq_from_chip,
    input  logic        sd_dq_chip_oe
);

    wire [15:0] sdram_dq_bus;
    assign sdram_dq_bus    = sd_dq_chip_oe ? sd_dq_from_chip : 16'hZZZZ;
    assign sd_dq_from_ctrl = sdram_dq_bus;

    logic        sd_req;
    logic        sd_we;
    logic [18:0] sd_addr;
    logic [31:0] sd_wdata;
    logic        sd_ack;
    logic [31:0] sd_rdata;

    sdram_ctrl #(
        .INIT_WAIT_CYCLES(16'd16) // short 16-cycle power-on wait for fast sim
    ) u_ctrl (
        .clk       (clk),
        .reset     (reset),
        .req       (sd_req),
        .we        (sd_we),
        .addr      (sd_addr),
        .wdata     (sd_wdata),
        .ack       (sd_ack),
        .rdata     (sd_rdata),
        .init_done (init_done),
        .sdram_ok  (sdram_ok),
        .SDRAM_CLK (SDRAM_CLK),
        .SDRAM_CKE (SDRAM_CKE),
        .SDRAM_A   (SDRAM_A),
        .SDRAM_BA  (SDRAM_BA),
        .SDRAM_DQ  (sdram_dq_bus),
        .SDRAM_DQML(SDRAM_DQML),
        .SDRAM_DQMH(SDRAM_DQMH),
        .SDRAM_nCS (SDRAM_nCS),
        .SDRAM_nCAS(SDRAM_nCAS),
        .SDRAM_nRAS(SDRAM_nRAS),
        .SDRAM_nWE (SDRAM_nWE)
    );

    logic [3:0]  lane_req;
    logic [3:0]  lane_we;
    logic [16:0] lane_addr  [0:3];
    logic [31:0] lane_wdata [0:3];
    /* verilator lint_off UNUSED */
    logic [3:0]  lane_ack;
    /* verilator lint_on UNUSED */
    logic [31:0] lane_rdata;

    assign lane_req[3:1] = 3'b000;
    assign lane_we[3:1]  = 3'b000;
    assign lane_addr[1]  = 17'd0;
    assign lane_addr[2]  = 17'd0;
    assign lane_addr[3]  = 17'd0;
    assign lane_wdata[1] = 32'd0;
    assign lane_wdata[2] = 32'd0;
    assign lane_wdata[3] = 32'd0;

    sdram_hash_arb #(
        .NUM_LANES (4),
        .SKIP_CLEAR(1'b1) // C++ SDRAM model initializes zeroed (saves 2M sim ticks)
    ) u_arb (
        .clk        (clk),
        .reset      (reset),
        .init_done  (init_done),
        .sdram_ok   (sdram_ok),
        .sd_req     (sd_req),
        .sd_we      (sd_we),
        .sd_addr    (sd_addr),
        .sd_wdata   (sd_wdata),
        .sd_ack     (sd_ack),
        .sd_rdata   (sd_rdata),
        .sdram_ready(sdram_ready),
        .lane_req   (lane_req),
        .lane_we    (lane_we),
        .lane_addr  (lane_addr),
        .lane_wdata (lane_wdata),
        .lane_ack   (lane_ack),
        .lane_rdata (lane_rdata)
    );

    zstd_lane #(
        .MAX_IN_BYTES    (20480),
        .USE_SDRAM_CHAINS(1'b1)
    ) u_lane0 (
        .clk        (clk),
        .rst_n      (~reset),
        .in_wr_en   (in_wr_en),
        .in_wr_addr (in_wr_addr),
        .in_wr_data (in_wr_data),
        .start      (start),
        .high_comp  (high_comp),
        .in_len     (in_len),
        .busy       (busy),
        .done       (done),
        .out_len    (out_len),
        .out_rd_addr(out_rd_addr),
        .out_rd_data(out_rd_data),
        .sd_req     (lane_req[0]),
        .sd_we      (lane_we[0]),
        .sd_addr    (lane_addr[0]),
        .sd_wdata   (lane_wdata[0]),
        .sd_ack     (lane_ack[0]),
        .sd_rdata   (lane_rdata)
    );

endmodule
