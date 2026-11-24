// =============================================================================
// zstd_in_ram.sv — 20,480 x 8-bit True Dual-Port M10K RAM for zstd_lane
//
// Uses plain behavioral array under Verilator simulation and explicit Intel
// Cyclone V `altsyncram` (BIDIR_DUAL_PORT, M10K) under Quartus synthesis so
// Quartus does not duplicate the 20 KB input buffer into two 20-M10K copies
// (saves 20 M10K per lane = 80 M10K across 4 parallel Zstd lanes!).
// =============================================================================
`timescale 1ns/1ps

module zstd_in_ram #(
    parameter int DEPTH = 20480
)(
    input  logic        clk,
    input  logic        we_a,
    input  logic [14:0] addr_a,
    input  logic [7:0]  din_a,
    output logic [7:0]  q_a,
    input  logic [14:0] addr_b,
    output logic [7:0]  q_b
);

`ifdef VERILATOR
    logic [7:0] mem [0:DEPTH-1];
    always_ff @(posedge clk) begin
        if (we_a) begin
            mem[addr_a] <= din_a;
        end
        q_a <= mem[addr_a];
    end
    always_ff @(posedge clk) begin
        q_b <= mem[addr_b];
    end
`else
    altsyncram #(
        .operation_mode         ("BIDIR_DUAL_PORT"),
        .width_a                (8),
        .widthad_a              (15),
        .numwords_a             (DEPTH),
        .width_b                (8),
        .widthad_b              (15),
        .numwords_b             (DEPTH),
        .lpm_type               ("altsyncram"),
        .width_byteena_a        (1),
        .width_byteena_b        (1),
        .outdata_reg_a          ("UNREGISTERED"),
        .outdata_reg_b          ("UNREGISTERED"),
        .indata_reg_b           ("CLOCK0"),
        .wrcontrol_wraddress_reg_b("CLOCK0"),
        .address_reg_b          ("CLOCK0"),
        .read_during_write_mode_port_a("NEW_DATA_NO_NBE_READ"),
        .read_during_write_mode_port_b("NEW_DATA_NO_NBE_READ"),
        .read_during_write_mode_mixed_ports("DONT_CARE"),
        .ram_block_type         ("M10K"),
        .clock_enable_input_a   ("BYPASS"),
        .clock_enable_input_b   ("BYPASS"),
        .clock_enable_output_a  ("BYPASS"),
        .clock_enable_output_b  ("BYPASS"),
        .intended_device_family ("Cyclone V")
    ) u_ram (
        .clock0         (clk),
        .wren_a         (we_a),
        .address_a      (addr_a),
        .data_a         (din_a),
        .q_a            (q_a),
        .wren_b         (1'b0),
        .address_b      (addr_b),
        .data_b         (8'd0),
        .q_b            (q_b),
        .aclr0          (1'b0),
        .aclr1          (1'b0),
        .addressstall_a (1'b0),
        .addressstall_b (1'b0),
        .byteena_a      (1'b1),
        .byteena_b      (1'b1),
        .clock1         (1'b1),
        .clocken0       (1'b1),
        .clocken1       (1'b1),
        .clocken2       (1'b1),
        .clocken3       (1'b1),
        .eccstatus      (),
        .rden_a         (1'b1),
        .rden_b         (1'b1)
    );
`endif

endmodule
