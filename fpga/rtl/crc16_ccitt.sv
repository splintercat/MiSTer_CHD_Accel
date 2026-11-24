// =============================================================================
// crc16_ccitt.sv — Streaming 1-byte/cycle CCITT CRC-16 (poly 0x1021, init 0xFFFF)
// Matches MAME / libchdr chd_crc16() for CHD v5 hunk map verification.
// =============================================================================
`timescale 1ns/1ps

module crc16_ccitt (
    input  logic        clk,
    input  logic        rst_n,
    input  logic        init,
    input  logic        in_valid,
    input  logic [7:0]  in_data,
    output logic [15:0] crc
);

    function automatic logic [15:0] crc16_byte(
        input logic [15:0] c_in,
        input logic [7:0]  d_in
    );
        logic [15:0] c;
        integer i;
        begin
            c = c_in ^ {d_in, 8'h00};
            for (i = 0; i < 8; i = i + 1) begin
                if (c[15])
                    c = {c[14:0], 1'b0} ^ 16'h1021;
                else
                    c = {c[14:0], 1'b0};
            end
            crc16_byte = c;
        end
    endfunction

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            crc <= 16'hFFFF;
        end else if (init) begin
            crc <= in_valid ? crc16_byte(16'hFFFF, in_data) : 16'hFFFF;
        end else if (in_valid) begin
            crc <= crc16_byte(crc, in_data);
        end
    end

endmodule
