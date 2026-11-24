// =============================================================================
// text_vram.sv — Dual-Clock Mixed-Width 80x30 Character+Color Framebuffer RAM
//
// Port A (Write, 100 MHz clk_accel): 1024 x 64-bit (600 words used = 4800 B)
// Port B (Read,   50 MHz clk_vid)  : 4096 x 16-bit (2400 cells used = 80x30)
//
// Uses explicit Cyclone V M10K `altsyncram` in synthesis for guaranteed native
// dual-clock mixed-width BRAM inference (~7 M10Ks), with a clean behavioral
// fallback for Verilator / Icarus Verilog simulation.
// =============================================================================
`timescale 1ns/1ps

module text_vram (
    input  logic        wr_clk,
    input  logic        wr_en,
    input  logic [9:0]  wr_addr,
    input  logic [63:0] wr_data,

    input  logic        rd_clk,
    input  logic [11:0] rd_addr,
    output logic [15:0] rd_data
);

`ifdef VERILATOR
    reg [15:0] mem [0:4095];
    always @(posedge wr_clk) begin
        if (wr_en) begin
            mem[{wr_addr, 2'b00}] <= wr_data[15:0];
            mem[{wr_addr, 2'b01}] <= wr_data[31:16];
            mem[{wr_addr, 2'b10}] <= wr_data[47:32];
            mem[{wr_addr, 2'b11}] <= wr_data[63:48];
        end
    end
    always @(posedge rd_clk) begin
        rd_data <= mem[rd_addr];
    end
`else
    altsyncram #(
        .address_aclr_b          ("NONE"),
        .address_reg_b           ("CLOCK1"),
        .clock_enable_input_a    ("BYPASS"),
        .clock_enable_input_b    ("BYPASS"),
        .clock_enable_output_b   ("BYPASS"),
        .intended_device_family  ("Cyclone V"),
        .lpm_type                ("altsyncram"),
        .numwords_a              (1024),
        .numwords_b              (4096),
        .operation_mode          ("DUAL_PORT"),
        .outdata_aclr_b          ("NONE"),
        .outdata_reg_b           ("UNREGISTERED"),
        .power_up_uninitialized  ("FALSE"),
        .ram_block_type          ("M10K"),
        .widthad_a               (10),
        .widthad_b               (12),
        .width_a                 (64),
        .width_b                 (16),
        .width_byteena_a         (1)
    ) u_vram (
        .clock0         (wr_clk),
        .wren_a         (wr_en),
        .address_a      (wr_addr),
        .data_a         (wr_data),
        .clock1         (rd_clk),
        .address_b      (rd_addr),
        .q_b            (rd_data),
        .aclr0          (1'b0),
        .aclr1          (1'b0),
        .addressstall_a (1'b0),
        .addressstall_b (1'b0),
        .byteena_a      (1'b1),
        .byteena_b      (1'b1),
        .clocken0       (1'b1),
        .clocken1       (1'b1),
        .clocken2       (1'b1),
        .clocken3       (1'b1),
        .data_b         (16'd0),
        .eccstatus      (),
        .q_a            (),
        .rden_a         (1'b1),
        .rden_b         (1'b1),
        .wren_b         (1'b0)
    );
`endif

endmodule
