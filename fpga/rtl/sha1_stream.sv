// =============================================================================
// sha1_stream.sv — Double-Buffered Streaming FIPS 180-4 SHA-1 Core
//
// Features:
//   - Accepts arbitrary byte-length streams (including 0 bytes and multi-GB CDs)
//   - Double-buffered 64-byte ingest overlaps block ingestion with 80-cycle
//     compression (~79 MB/s sustained at 100 MHz on Cyclone V)
//   - 16-word sliding W-window (zero BRAM, minimal mux depth, high Fmax)
//
// Protocol:
//   1. Pulse `start` for 1 cycle to reset state to NIST IV.
//   2. Stream bytes with `in_valid && in_ready`. Can pause arbitrarily between
//      DMA hunks/chunks.
//   3. Pulse `finish` for 1 cycle (when `in_ready` is high, or with the last
//      byte) to append 0x80 + zero padding + 64-bit big-endian bit length.
//   4. Wait for `done` == 1; read 160-bit `digest` ({h0, h1, h2, h3, h4}).
// =============================================================================
`timescale 1ns/1ps

module sha1_stream (
    input  logic         clk,
    input  logic         rst_n,
    input  logic         start,
    input  logic         in_valid,
    input  logic [7:0]   in_data,
    input  logic         finish,
    output logic         in_ready,
    output logic         busy,
    output logic         done,
    output logic [159:0] digest
);

    localparam logic [31:0] H0_INIT = 32'h67452301;
    localparam logic [31:0] H1_INIT = 32'hEFCDAB89;
    localparam logic [31:0] H2_INIT = 32'h98BADCFE;
    localparam logic [31:0] H3_INIT = 32'h10325476;
    localparam logic [31:0] H4_INIT = 32'hC3D2E1F0;

    // Ingest FSM
    typedef enum logic [2:0] {
        ING_IDLE      = 3'd0,
        ING_DATA      = 3'd1,
        ING_WAIT_SLOT = 3'd2,
        ING_PAD_FIRST = 3'd3,
        ING_PAD_ZERO  = 3'd4,
        ING_WAIT_DONE = 3'd5
    } ing_state_t;

    ing_state_t ing_state;

    // 64-byte ingest staging buffer (16 x 32-bit big-endian words)
    logic [31:0] buf_w [0:15];
    logic [5:0]  buf_idx;      // 0..63 byte offset in current staging block
    logic        buf_ready;    // 1 when buf_w holds a complete 64-byte block waiting for compressor
    logic        buf_is_final; // 1 if the staged block is the final padded block
    logic [63:0] total_bits;

    // Compressor state (80-round sliding window)
    logic        comp_busy;
    logic        comp_is_final;
    logic [6:0]  round;        // 0..79
    logic [31:0] w [0:15];
    logic [31:0] h0, h1, h2, h3, h4;
    logic [31:0] a, b, c, d, e;

    assign digest   = {h0, h1, h2, h3, h4};
    assign in_ready = (ing_state == ING_DATA) && !buf_ready;
    assign busy     = (ing_state != ING_IDLE) || comp_busy || buf_ready;

    // Helper: 32-bit left rotation
    function automatic logic [31:0] rotl32(input logic [31:0] x, input int unsigned n);
        rotl32 = (x << n) | (x >> (32 - n));
    endfunction

    // Combinational SHA-1 round logic
    logic [31:0] f_val, k_val, temp_val, w_next;
    always_comb begin
        if (round < 7'd20) begin
            f_val = (b & c) | ((~b) & d);
            k_val = 32'h5A827999;
        end else if (round < 7'd40) begin
            f_val = b ^ c ^ d;
            k_val = 32'h6ED9EBA1;
        end else if (round < 7'd60) begin
            f_val = (b & c) | (b & d) | (c & d);
            k_val = 32'h8F1BBCDC;
        end else begin
            f_val = b ^ c ^ d;
            k_val = 32'hCA62C1D6;
        end

        temp_val = rotl32(a, 5) + f_val + e + k_val + w[0];
        w_next   = rotl32(w[13] ^ w[8] ^ w[2] ^ w[0], 1);
    end

    // Helper: place one byte into a 32-bit big-endian word at lane [1:0]
    function automatic logic [31:0] put_byte_be(
        input logic [31:0] word_in,
        input logic [1:0]  lane,
        input logic [7:0]  val
    );
        case (lane)
            2'd0: put_byte_be = {val, word_in[23:0]};
            2'd1: put_byte_be = {word_in[31:24], val, word_in[15:0]};
            2'd2: put_byte_be = {word_in[31:16], val, word_in[7:0]};
            2'd3: put_byte_be = {word_in[31:8], val};
        endcase
    endfunction

    // Determine whether compressor can accept buf_w on this clock edge
    wire comp_finishing = comp_busy && (round == 7'd79);
    wire comp_can_load  = (!comp_busy || comp_finishing);
    wire launch_comp    = buf_ready && comp_can_load;

    integer i;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ing_state            <= ING_IDLE;
            buf_idx              <= 6'd0;
            buf_ready            <= 1'b0;
            buf_is_final         <= 1'b0;
            total_bits           <= 64'd0;

            comp_busy            <= 1'b0;
            comp_is_final        <= 1'b0;
            round                <= 7'd0;
            h0                   <= H0_INIT;
            h1                   <= H1_INIT;
            h2                   <= H2_INIT;
            h3                   <= H3_INIT;
            h4                   <= H4_INIT;
            a                    <= 32'd0;
            b                    <= 32'd0;
            c                    <= 32'd0;
            d                    <= 32'd0;
            e                    <= 32'd0;
            done                 <= 1'b0;
            for (i = 0; i < 16; i = i + 1) begin
                buf_w[i] <= 32'd0;
                w[i]     <= 32'd0;
            end
        end else if (start) begin
            ing_state            <= ING_DATA;
            buf_idx              <= 6'd0;
            buf_ready            <= 1'b0;
            buf_is_final         <= 1'b0;
            total_bits           <= 64'd0;

            comp_busy            <= 1'b0;
            comp_is_final        <= 1'b0;
            round                <= 7'd0;
            h0                   <= H0_INIT;
            h1                   <= H1_INIT;
            h2                   <= H2_INIT;
            h3                   <= H3_INIT;
            h4                   <= H4_INIT;
            done                 <= 1'b0;
            for (i = 0; i < 16; i = i + 1) begin
                buf_w[i] <= 32'd0;
            end
        end else begin
            // -----------------------------------------------------------------
            // 1. Compressor Pipeline (80 cycles per 64-byte block)
            // -----------------------------------------------------------------
            if (comp_busy) begin
                if (round == 7'd79) begin
                    // Accumulate final round into h0..h4
                    h0 <= h0 + temp_val;
                    h1 <= h1 + a;
                    h2 <= h2 + rotl32(b, 30);
                    h3 <= h3 + c;
                    h4 <= h4 + d;

                    if (launch_comp) begin
                        // Immediately chain into next staged block with updated h0..h4
                        comp_busy     <= 1'b1;
                        comp_is_final <= buf_is_final;
                        round         <= 7'd0;
                        a             <= h0 + temp_val;
                        b             <= h1 + a;
                        c             <= h2 + rotl32(b, 30);
                        d             <= h3 + c;
                        e             <= h4 + d;
                        for (i = 0; i < 16; i = i + 1) begin
                            w[i] <= buf_w[i];
                        end
                    end else begin
                        comp_busy <= 1'b0;
                        if (comp_is_final) begin
                            done <= 1'b1;
                        end
                    end
                end else begin
                    // Advance SHA-1 round and 16-word sliding window
                    round <= round + 7'd1;
                    a     <= temp_val;
                    b     <= a;
                    c     <= rotl32(b, 30);
                    d     <= c;
                    e     <= d;
                    for (i = 0; i < 15; i = i + 1) begin
                        w[i] <= w[i + 1];
                    end
                    w[15] <= w_next;
                end
            end else if (launch_comp) begin
                // Start compressing staged block from idle
                comp_busy     <= 1'b1;
                comp_is_final <= buf_is_final;
                round         <= 7'd0;
                a             <= h0;
                b             <= h1;
                c             <= h2;
                d             <= h3;
                e             <= h4;
                for (i = 0; i < 16; i = i + 1) begin
                    w[i] <= buf_w[i];
                end
            end

            // Clear buf_ready when handoff to compressor occurs
            if (launch_comp) begin
                buf_ready    <= 1'b0;
                buf_is_final <= 1'b0;
            end

            // -----------------------------------------------------------------
            // 2. Byte Ingest & FIPS 180-4 Padding FSM
            // -----------------------------------------------------------------
            case (ing_state)
                ING_IDLE: begin
                    // Wait for start
                end

                ING_DATA: begin
                    if (!buf_ready) begin
                        if (in_valid) begin
                            buf_w[buf_idx[5:2]] <= put_byte_be(buf_w[buf_idx[5:2]], buf_idx[1:0], in_data);
                            total_bits          <= total_bits + 64'd8;

                            if (buf_idx == 6'd63) begin
                                // Completed a 64-byte data block
                                buf_ready    <= 1'b1;
                                buf_is_final <= 1'b0;
                                buf_idx      <= 6'd0;
                                if (finish) begin
                                    // Need a fresh block starting with 0x80 + zeros + length
                                    ing_state <= ING_WAIT_SLOT;
                                end
                            end else begin
                                buf_idx <= buf_idx + 6'd1;
                                if (finish) begin
                                    ing_state <= ING_PAD_FIRST;
                                end
                            end
                        end else if (finish) begin
                            // Finish asserted with no byte on this cycle (also handles 0-byte msg)
                            ing_state <= ING_PAD_FIRST;
                        end
                    end
                end

                ING_WAIT_SLOT: begin
                    // Wait until the just-completed 64-byte data block is handed off
                    if (!buf_ready || launch_comp) begin
                        for (i = 0; i < 16; i = i + 1) begin
                            buf_w[i] <= 32'd0;
                        end
                        buf_idx   <= 6'd0;
                        ing_state <= ING_PAD_FIRST;
                    end
                end

                ING_PAD_FIRST: begin
                    // Append 0x80 at buf_idx and zero remaining bytes in this block
                    if (!buf_ready || launch_comp) begin
                        // Zero all words strictly after buf_idx[5:2], and lower lanes of current word
                        for (i = 0; i < 16; i = i + 1) begin
                            if (i > {28'd0, buf_idx[5:2]}) begin
                                buf_w[i] <= 32'd0;
                            end
                        end

                        case (buf_idx[1:0])
                            2'd0: buf_w[buf_idx[5:2]] <= 32'h80000000;
                            2'd1: buf_w[buf_idx[5:2]] <= {buf_w[buf_idx[5:2]][31:24], 24'h800000};
                            2'd2: buf_w[buf_idx[5:2]] <= {buf_w[buf_idx[5:2]][31:16], 16'h8000};
                            2'd3: buf_w[buf_idx[5:2]] <= {buf_w[buf_idx[5:2]][31:8],  8'h80};
                        endcase

                        if (buf_idx >= 6'd56) begin
                            // Not enough room for 8-byte length in this block; emit it then a zero+length block
                            buf_ready            <= 1'b1;
                            buf_is_final         <= 1'b0;
                            ing_state            <= ING_PAD_ZERO;
                        end else begin
                            // Fits in this block! Place 64-bit big-endian total_bits in words 14 & 15
                            buf_w[14]    <= total_bits[63:32];
                            buf_w[15]    <= total_bits[31:0];
                            buf_ready    <= 1'b1;
                            buf_is_final <= 1'b1;
                            ing_state    <= ING_WAIT_DONE;
                        end
                    end
                end

                ING_PAD_ZERO: begin
                    // Wait for the 0x80 overflow block to launch, then stage final all-zero + length block
                    if (!buf_ready || launch_comp) begin
                        for (i = 0; i < 14; i = i + 1) begin
                            buf_w[i] <= 32'd0;
                        end
                        buf_w[14]            <= total_bits[63:32];
                        buf_w[15]            <= total_bits[31:0];
                        buf_ready            <= 1'b1;
                        buf_is_final         <= 1'b1;
                        ing_state            <= ING_WAIT_DONE;
                    end
                end

                ING_WAIT_DONE: begin
                    if (done) begin
                        ing_state <= ING_IDLE;
                    end
                end

                default: ing_state <= ING_IDLE;
            endcase
        end
    end

endmodule
