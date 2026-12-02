// =============================================================================
// zstd_lane.sv — Synthesizable RFC 8878 Fast-Zstandard Hardware Compressor Lane
//
// Target: Intel Cyclone V SE (MiSTer FPGA / SuperStation One) @ 100 MHz
//
// Features:
//   - Produces 100% RFC 8878 compliant Zstandard frames verified directly
//     against libzstd ZSTD_decompress().
//   - Sized for CHD cdzs base hunks: 9,408 B (4-frame) and 18,816 B (8-frame),
//     supporting any in_len from 0 to 20,480 bytes.
//   - RLE Block fast-path (all identical bytes -> 10-11 byte Zstd frame).
//   - 2-way set-associative MRU 4-byte hash table (2 x 2048 entries, 8 M10K)
//     with 5-bit generation tag for zero-cycle reset between hunks.
//   - RFC 8878 repeat-offset tracking (rep1=1, rep2=4, rep3=8, ll==0 aware).
//   - Raw and RLE Literals blocks.
//   - Predefined-mode FSE sequence encoder (LL, ML, OF) using ROM tables in
//     zstd_fse_rom.svh + LSB-first reverse sequence bitstream + sentinel bit.
//   - Automatic Raw Block fallback whenever compressed block >= in_len.
// =============================================================================
`timescale 1ns/1ps

module zstd_lane #(
    parameter int MAX_IN_BYTES     = 20480,
    parameter bit USE_SDRAM_CHAINS = 1'b0   // 0=2-way M10K hash, 1=64K SDRAM 16-deep chains (0 hash M10Ks!)
)(
    input  logic        clk,
    input  logic        rst_n,

    // Input buffer write port (load bytes 0..in_len-1 while busy==0)
    input  logic        in_wr_en,
    input  logic [14:0] in_wr_addr,
    input  logic [7:0]  in_wr_data,

    // Control & status
    input  logic        start,
    input  logic        high_comp,  // 0 = Fast greedy + Raw lits, 1 = High/Ultra (Lazy2 + Custom FSE + Huffman)
    input  logic [14:0] in_len,
    output logic        busy,
    output logic        done,
    output logic [15:0] out_len,

    // Output buffer read port (read bytes 0..out_len-1 after done==1)
    input  logic [14:0] out_rd_addr,
    output logic [7:0]  out_rd_data,

    // External SDRAM 64K-head + 32K-chain port (active only when USE_SDRAM_CHAINS==1)
    output logic        sd_req,
    output logic        sd_we,
    output logic [16:0] sd_addr,
    output logic [31:0] sd_wdata,
    input  logic        sd_ack,
    input  logic [31:0] sd_rdata
);

    `include "zstd_fse_rom.svh"

    // =========================================================================
    // RFC 8878 Code/Bits Mapping Functions (LL, ML, OF)
    // =========================================================================

    // Literal Length -> {ll_bits[4:0], ll_code[5:0]}
    function automatic logic [10:0] map_ll_code(input logic [14:0] ll);
        logic [5:0] code;
        logic [4:0] bits;
        begin
            if      (ll < 15'd16)    begin code = ll[5:0];                       bits = 5'd0;  end
            else if (ll < 15'd18)    begin code = 6'd16;                         bits = 5'd1;  end
            else if (ll < 15'd20)    begin code = 6'd17;                         bits = 5'd1;  end
            else if (ll < 15'd22)    begin code = 6'd18;                         bits = 5'd1;  end
            else if (ll < 15'd24)    begin code = 6'd19;                         bits = 5'd1;  end
            else if (ll < 15'd28)    begin code = 6'd20;                         bits = 5'd2;  end
            else if (ll < 15'd32)    begin code = 6'd21;                         bits = 5'd2;  end
            else if (ll < 15'd40)    begin code = 6'd22;                         bits = 5'd3;  end
            else if (ll < 15'd48)    begin code = 6'd23;                         bits = 5'd3;  end
            else if (ll < 15'd64)    begin code = 6'd24;                         bits = 5'd4;  end
            else if (ll < 15'd128)   begin code = 6'd25;                         bits = 5'd6;  end
            else if (ll < 15'd256)   begin code = 6'd26;                         bits = 5'd7;  end
            else if (ll < 15'd512)   begin code = 6'd27;                         bits = 5'd8;  end
            else if (ll < 15'd1024)  begin code = 6'd28;                         bits = 5'd9;  end
            else if (ll < 15'd2048)  begin code = 6'd29;                         bits = 5'd10; end
            else if (ll < 15'd4096)  begin code = 6'd30;                         bits = 5'd11; end
            else if (ll < 15'd8192)  begin code = 6'd31;                         bits = 5'd12; end
            else if (ll < 15'd16384) begin code = 6'd32;                         bits = 5'd13; end
            else                     begin code = 6'd33;                         bits = 5'd14; end
            map_ll_code = {bits, code};
        end
    endfunction

    // Match Length Base (match_len - 3) -> {ml_bits[4:0], ml_code[5:0]}
    function automatic logic [10:0] map_ml_code(input logic [14:0] mlb);
        logic [5:0] code;
        logic [4:0] bits;
        begin
            if      (mlb < 15'd32)    begin code = mlb[5:0];                     bits = 5'd0;  end
            else if (mlb < 15'd34)    begin code = 6'd32;                        bits = 5'd1;  end
            else if (mlb < 15'd36)    begin code = 6'd33;                        bits = 5'd1;  end
            else if (mlb < 15'd38)    begin code = 6'd34;                        bits = 5'd1;  end
            else if (mlb < 15'd40)    begin code = 6'd35;                        bits = 5'd1;  end
            else if (mlb < 15'd44)    begin code = 6'd36;                        bits = 5'd2;  end
            else if (mlb < 15'd48)    begin code = 6'd37;                        bits = 5'd2;  end
            else if (mlb < 15'd56)    begin code = 6'd38;                        bits = 5'd3;  end
            else if (mlb < 15'd64)    begin code = 6'd39;                        bits = 5'd3;  end
            else if (mlb < 15'd80)    begin code = 6'd40;                        bits = 5'd4;  end
            else if (mlb < 15'd96)    begin code = 6'd41;                        bits = 5'd4;  end
            else if (mlb < 15'd128)   begin code = 6'd42;                        bits = 5'd5;  end
            else if (mlb < 15'd256)   begin code = 6'd43;                        bits = 5'd7;  end
            else if (mlb < 15'd512)   begin code = 6'd44;                        bits = 5'd8;  end
            else if (mlb < 15'd1024)  begin code = 6'd45;                        bits = 5'd9;  end
            else if (mlb < 15'd2048)  begin code = 6'd46;                        bits = 5'd10; end
            else if (mlb < 15'd4096)  begin code = 6'd47;                        bits = 5'd11; end
            else if (mlb < 15'd8192)  begin code = 6'd48;                        bits = 5'd12; end
            else if (mlb < 15'd16384) begin code = 6'd49;                        bits = 5'd13; end
            else                      begin code = 6'd50;                        bits = 5'd14; end
            map_ml_code = {bits, code};
        end
    endfunction

    /* verilator lint_off UNUSED */
    // Offset Base (>= 1) -> of_code = floor(log2(offBase)) (0..15)
    function automatic logic [5:0] map_of_code(input logic [15:0] offb);
        begin
            if      (offb[15]) map_of_code = 6'd15;
            else if (offb[14]) map_of_code = 6'd14;
            else if (offb[13]) map_of_code = 6'd13;
            else if (offb[12]) map_of_code = 6'd12;
            else if (offb[11]) map_of_code = 6'd11;
            else if (offb[10]) map_of_code = 6'd10;
            else if (offb[9])  map_of_code = 6'd9;
            else if (offb[8])  map_of_code = 6'd8;
            else if (offb[7])  map_of_code = 6'd7;
            else if (offb[6])  map_of_code = 6'd6;
            else if (offb[5])  map_of_code = 6'd5;
            else if (offb[4])  map_of_code = 6'd4;
            else if (offb[3])  map_of_code = 6'd3;
            else if (offb[2])  map_of_code = 6'd2;
            else if (offb[1])  map_of_code = 6'd1;
            else               map_of_code = 6'd0;
        end
    endfunction

    // 4-byte Knuth multiplicative hash -> 11-bit index (0..2047)
    function automatic logic [10:0] hash4_idx(
        input logic [7:0] b0,
        input logic [7:0] b1,
        input logic [7:0] b2,
        input logic [7:0] b3
    );
        logic [31:0] prod;
        begin
            prod = {b3, b2, b1, b0} * 32'h9E3779B1;
            hash4_idx = prod[31:21];
        end
    endfunction

    function automatic logic [15:0] hash4_16(
        input logic [7:0] b0,
        input logic [7:0] b1,
        input logic [7:0] b2,
        input logic [7:0] b3
    );
        logic [31:0] prod;
        begin
            prod     = {b3, b2, b1, b0} * 32'h9E3779B1;
            hash4_16 = prod[31:16];
        end
    endfunction

    // Low-bit mask helper for up to 16 bits
    function automatic logic [15:0] mask_low16(input logic [15:0] val, input logic [4:0] nb);
        logic [16:0] m;
        begin
            m = (17'd1 << nb) - 17'd1;
            mask_low16 = val & m[15:0];
        end
    endfunction
    /* verilator lint_on UNUSED */

    // =========================================================================
    // On-Chip BRAMs (M10K Inferred on Cyclone V)
    // =========================================================================

    // 1. Input buffer (True Dual-Port M10K: Port A muxes DMA write / scan read, Port B match read)
    //    Explicit altsyncram wrapper avoids duplicating the 20 KB RAM (20 M10K instead of 40 M10K!)
    logic [14:0] in_a_addr;
    logic [14:0] in_b_addr;
    logic [7:0]  in_a_q;
    logic [7:0]  in_b_q;
    wire  [14:0] in_port_a_addr = in_wr_en ? in_wr_addr : in_a_addr;

    zstd_in_ram #(
        .DEPTH(MAX_IN_BYTES)
    ) u_in_mem (
        .clk    (clk),
        .we_a   (in_wr_en),
        .addr_a (in_port_a_addr),
        .din_a  (in_wr_data),
        .q_a    (in_a_q),
        .addr_b (in_b_addr),
        .q_b    (in_b_q)
    );

    // 2. Literals buffer (Single-Port Write / Read)
    (* ramstyle = "M10K" *) logic [7:0] lit_mem [0:MAX_IN_BYTES-1];
    logic        lit_wr_en;
    logic [14:0] lit_wr_addr;
    logic [7:0]  lit_wr_data;
    logic [14:0] lit_rd_addr;
    logic [7:0]  lit_rd_q;

    // Huffman literal encoder submodule signals (3 M10Ks per lane!)
    logic        huf_start;
    logic [14:0] huf_lit_rd_addr;
    logic        huf_out_wr_en;
    logic [14:0] huf_out_wr_addr;
    logic [7:0]  huf_out_wr_data;
    logic        huf_done;
    logic        huf_ok;
    logic [14:0] huf_out_end;

    wire [14:0] lit_rd_addr_mux = (state == ST_HUF_RUN) ? huf_lit_rd_addr : lit_rd_addr;

    always_ff @(posedge clk) begin
        if (lit_wr_en) begin
            lit_mem[lit_wr_addr] <= lit_wr_data;
        end
        lit_rd_q <= lit_mem[lit_rd_addr_mux];
    end

    // 3. Output Zstd frame buffer (Port A internal write, Port B external read)
    //    +16 bytes headroom for Frame Header (7B) + Block Header (3B) on Raw fallback
    localparam int MAX_OUT_BYTES = MAX_IN_BYTES + 16;
    (* ramstyle = "M10K" *) logic [7:0] out_mem [0:MAX_OUT_BYTES-1];
    logic        out_wr_en;
    logic [14:0] out_wr_addr;
    logic [7:0]  out_wr_data;

    wire        out_wr_en_mux   = (state == ST_HUF_RUN)       ? huf_out_wr_en   :
                                  (state == ST_SEQ_FSE_BUILD) ? sf_out_wr_en    : out_wr_en;
    wire [14:0] out_wr_addr_mux = (state == ST_HUF_RUN)       ? huf_out_wr_addr :
                                  (state == ST_SEQ_FSE_BUILD) ? sf_out_wr_addr  : out_wr_addr;
    wire [7:0]  out_wr_data_mux = (state == ST_HUF_RUN)       ? huf_out_wr_data :
                                  (state == ST_SEQ_FSE_BUILD) ? sf_out_wr_data  : out_wr_data;

    always_ff @(posedge clk) begin
        if (out_wr_en_mux) begin
            out_mem[out_wr_addr_mux] <= out_wr_data_mux;
        end
    end
    always_ff @(posedge clk) begin
        out_rd_data <= out_mem[out_rd_addr];
    end

    zstd_huf_enc u_huf (
        .clk         (clk),
        .rst_n       (rst_n),
        .start       (huf_start),
        .total_lits  (total_lits),
        .out_base    (blk_body_start),
        .lit_rd_addr (huf_lit_rd_addr),
        .lit_rd_data (lit_rd_q),
        .out_wr_en   (huf_out_wr_en),
        .out_wr_addr (huf_out_wr_addr),
        .out_wr_data (huf_out_wr_data),
        .done        (huf_done),
        .ok          (huf_ok),
        .out_end     (huf_out_end)
    );

    // 4. 2-Way Set-Associative MRU Hash Table (2 x 2048 x 20-bit = 8 M10Ks/lane)
    //    Omitted completely when USE_SDRAM_CHAINS==1 (frees 32 M10K blocks across 4 lanes!)
    logic        hash_wr_en;
    logic [10:0] hash_wr_addr;
    logic [19:0] hash_wr_d0;
    logic [19:0] hash_wr_d1;
    logic [10:0] hash_rd_addr;
    logic [19:0] hash_q0;
    logic [19:0] hash_q1;

    generate
        if (!USE_SDRAM_CHAINS) begin : gen_m10k_hash
            (* ramstyle = "M10K" *) logic [19:0] hash_mem0 [0:2047];
            (* ramstyle = "M10K" *) logic [19:0] hash_mem1 [0:2047];
            always_ff @(posedge clk) begin
                if (hash_wr_en) begin
                    hash_mem0[hash_wr_addr] <= hash_wr_d0;
                    hash_mem1[hash_wr_addr] <= hash_wr_d1;
                end
                hash_q0 <= hash_mem0[hash_rd_addr];
                hash_q1 <= hash_mem1[hash_rd_addr];
            end
        end else begin : gen_no_m10k_hash
            /* verilator lint_off UNUSED */
            wire _unused_m10k_hash = &{1'b0, hash_wr_en, hash_wr_addr, hash_wr_d0, hash_wr_d1, hash_rd_addr};
            /* verilator lint_on UNUSED */
            assign hash_q0 = 20'd0;
            assign hash_q1 = 20'd0;
        end
    endgenerate

    // 5. Sequence Buffer (4096 x 46-bit: {lit_len[14:0], ml_base[14:0], off_base[15:0]})
    localparam int MAX_SEQS = 4095;
    (* ramstyle = "M10K" *) logic [45:0] seq_mem [0:4095];
    logic        seq_wr_en;
    logic [11:0] seq_wr_addr;
    logic [45:0] seq_wr_data;
    logic [11:0] seq_rd_addr;
    logic [45:0] seq_rd_q;

    always_ff @(posedge clk) begin
        if (seq_wr_en) begin
            seq_mem[seq_wr_addr] <= seq_wr_data;
        end
        seq_rd_q <= seq_mem[seq_rd_addr];
    end

    // 6. Custom/RLE Sequence FSE Builder & Stepper (1 M10K per lane!)
    logic        sf_start;
    logic [11:0] sf_seq_idx;
    logic        sf_out_wr_en;
    logic [14:0] sf_out_wr_addr;
    logic [7:0]  sf_out_wr_data;
    logic        sf_done;
    logic        sf_overflow;
    logic [14:0] sf_out_pos_out;
    logic [1:0]  sf_mode_ll, sf_mode_of, sf_mode_ml;
    logic [6:0]  sf_init_ll, sf_init_of, sf_init_ml;
    logic        sf_step_start;
    logic [1:0]  sf_step_stream;
    logic [5:0]  sf_step_sym;
    logic [6:0]  sf_step_cur_st;
    logic        sf_step_done;
    logic [2:0]  sf_step_nb;
    logic [6:0]  sf_step_next_st;

    zstd_seq_fse u_seq_fse (
        .clk          (clk),
        .rst_n        (rst_n),
        .start        (sf_start),
        .nb_seq       (nb_seq),
        .out_pos_in   (out_pos),
        .out_limit    (blk_body_start + len_reg),
        .seq_idx      (sf_seq_idx),
        .seq_ll_code  (latched_ll_map[5:0]),
        .seq_of_code  (latched_of_code),
        .seq_ml_code  (latched_ml_map[5:0]),
        .out_wr_en    (sf_out_wr_en),
        .out_wr_addr  (sf_out_wr_addr),
        .out_wr_data  (sf_out_wr_data),
        .done         (sf_done),
        .overflow     (sf_overflow),
        .out_pos_out  (sf_out_pos_out),
        .mode_ll      (sf_mode_ll),
        .mode_of      (sf_mode_of),
        .mode_ml      (sf_mode_ml),
        .init_st_ll   (sf_init_ll),
        .init_st_of   (sf_init_of),
        .init_st_ml   (sf_init_ml),
        .step_start   (sf_step_start),
        .step_stream  (sf_step_stream),
        .step_sym     (sf_step_sym),
        .step_cur_st  (sf_step_cur_st),
        .step_done    (sf_step_done),
        .step_nb      (sf_step_nb),
        .step_next_st (sf_step_next_st)
    );

    // =========================================================================
    // Main FSM State Definitions
    // =========================================================================
    typedef enum logic [5:0] {
        ST_IDLE           = 6'd0,
        ST_CLEAR_HASH     = 6'd1,
        ST_RLE_CHECK_RD   = 6'd2,
        ST_RLE_CHECK      = 6'd3,

        // LZ77 Pass 1
        ST_LZ_WIN_LOAD    = 6'd4,
        ST_LZ_HASH_CALC   = 6'd37,
        ST_LZ_HASH_RD     = 6'd5,
        ST_SD_RD_HEAD     = 6'd45,
        ST_SD_WR_HEAD     = 6'd46,
        ST_SD_WR_CHAIN    = 6'd47,
        ST_SD_RD_CHAIN    = 6'd48,
        ST_SD_CLR_HEAD    = 6'd49,
        ST_LZ_HASH_DECIDE = 6'd6,
        ST_LZ_CAND_INIT   = 6'd7,
        ST_LZ_CAND_CMP    = 6'd8,
        ST_LZ_CAND_NEXT   = 6'd9,
        ST_LZ_CAND_PICK   = 6'd39,
        ST_LZ_BACK_INIT   = 6'd40,
        ST_LZ_BACK_CMP    = 6'd41,
        ST_LZ_EMIT_SEQ    = 6'd10,
        ST_LZ_TAIL_RD     = 6'd11,
        ST_LZ_TAIL_CPY    = 6'd12,

        // Output Assembly: Frame Header + Block Header
        ST_HDR_WRITE      = 6'd13,

        // RLE Block Path
        ST_RLE_BLK_BODY   = 6'd14,

        // Compressed Block: Literals Section
        ST_HUF_RUN        = 6'd38,
        ST_LIT_HDR        = 6'd15,
        ST_LIT_CPY_RD     = 6'd16,
        ST_LIT_CPY        = 6'd17,

        // Compressed Block: Sequences Section Header + Custom/RLE FSE Builder
        ST_SEQ_HDR        = 6'd18,
        ST_SEQ_FSE_BUILD  = 6'd42,
        ST_SEQ_MODES_PATCH= 6'd43,

        // Compressed Block: Reverse FSE Bitstream Encoder
        ST_FSE_RD         = 6'd19,
        ST_FSE_LATCH      = 6'd20,
        ST_FSE_STEP_OF    = 6'd21,
        ST_FSE_STEP_ML    = 6'd22,
        ST_FSE_STEP_LL    = 6'd23,
        ST_FSE_CSTEP_WAIT = 6'd44,
        ST_FSE_EX_LL      = 6'd24,
        ST_FSE_EX_ML      = 6'd25,
        ST_FSE_EX_OF      = 6'd26,
        ST_FSE_FLUSH_ML   = 6'd27,
        ST_FSE_FLUSH_OF   = 6'd28,
        ST_FSE_FLUSH_LL   = 6'd29,
        ST_FSE_SENTINEL   = 6'd30,
        ST_FSE_DRAIN_LAST = 6'd31,

        // Block Header Backpatch or Raw Block Fallback
        ST_BLK_FINISH     = 6'd32,
        ST_RAW_HDR        = 6'd33,
        ST_RAW_CPY_RD     = 6'd34,
        ST_RAW_CPY        = 6'd35,
        ST_DONE           = 6'd36
    } state_t;

    state_t state;
    state_t drain_ret_state; // Return state after draining bit_acc bytes

    // =========================================================================
    // Working Registers
    // =========================================================================
    logic [14:0] len_reg;
    logic        high_comp_reg;
    logic [4:0]  gen_tag;          // 1..31; 0 triggers one-time full hash_mem clear
    logic [10:0] clear_idx;
    logic        hash_inited;

    // RLE detection
    logic [7:0]  in_first_byte;
    logic [14:0] scan_idx;

    // LZ77 registers
    logic [14:0] ip;
    logic [14:0] cur_lit_len;
    logic [14:0] total_lits;
    logic        lit_all_same;
    logic [7:0]  lit_first_byte;
    logic [11:0] nb_seq;

    // 4-byte sliding window at ip..ip+3
    logic [7:0]  win0, win1, win2, win3;
    logic [2:0]  win_load_cnt;

    // Repeat offsets & pre-registered candidates (pipelined across ST_LZ_HASH_CALC -> ST_LZ_HASH_RD)
    logic [14:0] rep1, rep2, rep3;
    logic [14:0] rep_a_off_r, rep_b_off_r, rep_c_off_r;
    logic [14:0] rep_a_pos_r, rep_b_pos_r, rep_c_pos_r;
    logic        rep_a_valid_r, rep_b_valid_r, rep_c_valid_r;

    // Candidate matching (M10K: 2-way; SDRAM: 64K-bucket x 16-deep linked chains)
    logic [10:0] cur_hash;
    logic [15:0] cur_hash16;
    logic [15:0] gen_tag16;
    logic [15:0] sd_clr_idx;
    logic [31:0] sd_head_q;
    logic [14:0] sd_chain_prev_pos;
    logic [4:0]  sd_chain_cnt;
    logic [14:0] saved_pos0, saved_pos1;
    logic        saved_q0_ok, saved_q1_ok, sd_head_ok_r;
    logic [2:0]  cand_stage;       // 0=none, 1=rep_a, 2=rep_b, 3=rep_c, 4=way0/sd_chain, 5=way1/done
    logic [14:0] cand_pos;
    logic [14:0] cand_len;
    logic [14:0] best_len;
    logic [14:0] best_offset;
    logic        best_is_rep;
    logic [1:0]  best_off_cls;     // 0=rep, 1=<256, 2=<2048, 3=>=2048
    logic        cand_is_rep;
    logic [1:0]  cand_off_cls;

    // 2-step lazy matching lookahead (active only in high_comp_reg mode)
    logic        lazy_active;
    logic        lazy_depth;       // 0=1st lazy step, 1=2nd lazy step (ZSTD_lazy2)
    logic [14:0] lazy_len;
    logic [14:0] lazy_off;
    logic        lazy_is_rep;
    logic [7:0]  lazy_lit;

    // Output assembly registers
    logic [14:0] out_pos;
    logic [14:0] blk_hdr_pos;
    logic [14:0] blk_body_start;
    logic [14:0] seq_modes_pos;
    logic [3:0]  hdr_step;
    logic [14:0] cpy_idx;
    logic        use_rle_block;

    // FSE reverse encoder registers
    logic [1:0]  seq_mode_ll, seq_mode_of, seq_mode_ml;
    logic [6:0]  seq_init_ll, seq_init_of, seq_init_ml;
    state_t      cstep_ret_state;
    logic [11:0] fse_seq_idx;
    logic        fse_is_first;     // 1 on seq[nb_seq-1]
    logic [14:0] fse_ll;
    logic [14:0] fse_mlb;
    logic [15:0] fse_offb;
    logic [5:0]  fse_ll_code;
    logic [4:0]  fse_ll_bits;
    logic [5:0]  fse_ml_code;
    logic [4:0]  fse_ml_bits;
    logic [5:0]  fse_of_code;      // also == of_bits
    logic [6:0]  st_ll;
    logic [6:0]  st_ml;
    logic [6:0]  st_of;            // 6b for Predef (32..63), 7b for Custom FSE-64 (64..127)

    // LSB-first 32-bit bit accumulator (drains 1 byte/cycle whenever bit_cnt >= 8)
    logic [31:0] bit_acc;
    logic [5:0]  bit_cnt;
    logic        draining;

    // Combinational FSE step results
    logic [9:0]  step_ll_res;
    logic [9:0]  step_ml_res;
    logic [8:0]  step_of_res;

    always_comb begin
        step_ll_res = fse_ll_step(st_ll, fse_ll_code);
        step_ml_res = fse_ml_step(st_ml, fse_ml_code);
        step_of_res = fse_of_step(st_of[5:0], fse_of_code);
    end

    // Combinational code mappings for latched sequence
    logic [10:0] latched_ll_map;
    logic [10:0] latched_ml_map;
    logic [5:0]  latched_of_code;
    always_comb begin
        latched_ll_map  = map_ll_code(seq_rd_q[45:31]);
        latched_ml_map  = map_ml_code(seq_rd_q[30:16]);
        latched_of_code = map_of_code(seq_rd_q[15:0]);
    end

    // Combinational hash for current window (11b for M10K, 16b for SDRAM)
    logic [15:0] win_hash16;
    logic [10:0] win_hash;
    always_comb begin
        win_hash16 = hash4_16(win0, win1, win2, win3);
        win_hash   = win_hash16[15:5];
    end

    // Status outputs
    assign busy = (state != ST_IDLE);

    // =========================================================================
    // Combinational BRAM Read Address Muxes
    // =========================================================================
    always_comb begin
        in_a_addr    = 15'd0;
        in_b_addr    = 15'd0;
        lit_rd_addr  = 15'd0;
        hash_rd_addr = cur_hash;
        seq_rd_addr  = (state == ST_SEQ_FSE_BUILD) ? sf_seq_idx : fse_seq_idx;

        case (state)
            ST_RLE_CHECK_RD,
            ST_RLE_CHECK: begin
                in_a_addr = scan_idx;
            end
            ST_LZ_WIN_LOAD: begin
                in_a_addr = (win_load_cnt == 3'd5) ? (ip + 15'd3) : (ip + {12'd0, win_load_cnt});
            end
            ST_LZ_CAND_INIT: begin
                in_a_addr = ip;
                in_b_addr = cand_pos;
            end
            ST_LZ_CAND_CMP: begin
                in_a_addr = ip + cand_len + 15'd1;
                in_b_addr = cand_pos + cand_len + 15'd1;
            end
            ST_LZ_BACK_INIT: begin
                in_a_addr = ip - 15'd1;
                in_b_addr = ip - best_offset - 15'd1;
            end
            ST_LZ_BACK_CMP: begin
                in_a_addr = ip - 15'd2;
                in_b_addr = ip - best_offset - 15'd2;
            end
            ST_LZ_TAIL_RD: begin
                in_a_addr = ip;
            end
            ST_LZ_TAIL_CPY: begin
                in_a_addr = ip + 15'd1;
            end
            ST_LIT_CPY_RD: begin
                lit_rd_addr = cpy_idx;
            end
            ST_LIT_CPY: begin
                lit_rd_addr = cpy_idx + 15'd1;
            end
            ST_RAW_CPY_RD: begin
                in_a_addr = cpy_idx;
            end
            ST_RAW_CPY: begin
                in_a_addr = cpy_idx + 15'd1;
            end
            default: begin
                in_a_addr = ip;
                in_b_addr = cand_pos;
            end
        endcase
    end

    // Helper: compute compressed block size and overflow check
    wire [15:0] cur_blk_bytes = {1'b0, out_pos} - {1'b0, blk_body_start};
    wire        comp_overflow = (cur_blk_bytes >= {1'b0, len_reg});

    // Helper: effective litLength > 0 (evaluated in ST_LZ_HASH_CALC to register rep_*_off_r)
    wire         eff_ll_gt0 = (cur_lit_len > 15'd0) || lazy_active;

    // Helper: calculate offBase and updated rep1/2/3 for (best_offset, cur_lit_len)
    logic [15:0] calc_off_base;
    logic [14:0] next_rep1, next_rep2, next_rep3;
    always_comb begin
        if (cur_lit_len > 15'd0) begin
            if (best_offset == rep1) begin
                calc_off_base = 16'd1;
                next_rep1     = rep1;
                next_rep2     = rep2;
                next_rep3     = rep3;
            end else if (best_offset == rep2) begin
                calc_off_base = 16'd2;
                next_rep1     = rep2;
                next_rep2     = rep1;
                next_rep3     = rep3;
            end else if (best_offset == rep3) begin
                calc_off_base = 16'd3;
                next_rep1     = rep3;
                next_rep2     = rep1;
                next_rep3     = rep2;
            end else begin
                calc_off_base = {1'b0, best_offset} + 16'd3;
                next_rep1     = best_offset;
                next_rep2     = rep1;
                next_rep3     = rep2;
            end
        end else begin
            // RFC 8878 Section 3.1.1.5 special rule when litLength == 0
            if (best_offset == rep2) begin
                calc_off_base = 16'd1;
                next_rep1     = rep2;
                next_rep2     = rep1;
                next_rep3     = rep3;
            end else if (best_offset == rep3) begin
                calc_off_base = 16'd2;
                next_rep1     = rep3;
                next_rep2     = rep1;
                next_rep3     = rep2;
            end else if ((rep1 > 15'd1) && (best_offset == (rep1 - 15'd1))) begin
                calc_off_base = 16'd3;
                next_rep1     = best_offset;
                next_rep2     = rep1;
                next_rep3     = rep2;
            end else begin
                calc_off_base = {1'b0, best_offset} + 16'd3;
                next_rep1     = best_offset;
                next_rep2     = rep1;
                next_rep3     = rep2;
            end
        end
    end

    // Combinational helpers for Quartus 17.0.2 compatibility (no local decls in always_ff)
    wire [15:0] fcs16_val     = {1'b0, len_reg} - 16'd256;
    wire [1:0]  lit_blk_type  = (total_lits >= 15'd2 && lit_all_same) ? 2'b01 : 2'b00;
    wire        try_huf_lits  = high_comp_reg && (total_lits >= 15'd64) && !lit_all_same;
    wire [14:0] early_cap     = high_comp_reg ? 15'd128 : 15'd16;
    wire [14:0] cand_off_w    = ip - cand_pos;
    wire [1:0]  cand_off_cls_w= cand_is_rep ? 2'd0 :
                                (cand_off_w < 15'd256)  ? 2'd1 :
                                (cand_off_w < 15'd2048) ? 2'd2 : 2'd3;
    wire        cand_min_ok   = cand_is_rep ? (cand_len >= 15'd3) : (cand_len >= 15'd4);
    wire        cand_beats_best =
        cand_min_ok && (
            (best_len == 15'd0) ||
            (!high_comp_reg && (cand_len > best_len)) ||
            (high_comp_reg && (
                (cand_off_cls < best_off_cls &&
                 ((cand_len >= best_len) || (cand_is_rep && !best_is_rep && best_off_cls >= 2'd2 && (cand_len + 15'd1 >= best_len)))) ||
                (cand_off_cls == best_off_cls && (cand_len > best_len)) ||
                (cand_off_cls > best_off_cls  && (cand_len >= best_len + 15'd2))
            ))
        );
    // Registered-input lazy check (evaluated in ST_LZ_CAND_PICK after best_len is registered!)
    wire        new_beats_lazy  =
        (best_len >= (lazy_len + 15'd2)) ||
        (best_len >= (lazy_len + 15'd1) && best_is_rep && !lazy_is_rep);
    wire [4:0]  fse_of_nb     = fse_of_code[4:0];
    wire [4:0]  sd_max_chain  = high_comp_reg ? 5'd16 : 5'd4;
    wire        sd_head_valid = (sd_head_q[31:16] == gen_tag16) && sd_head_q[15] && (sd_head_q[14:0] < ip);
    state_t     next_after_of_st;
    assign      next_after_of_st = (fse_seq_idx == 12'd0) ? ST_FSE_FLUSH_ML : ST_FSE_RD;

    // =========================================================================
    // Main Sequential FSM
    // =========================================================================
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state           <= ST_IDLE;
            drain_ret_state <= ST_IDLE;
            done            <= 1'b0;
            out_len         <= 16'd0;
            len_reg         <= 15'd0;
            high_comp_reg   <= 1'b0;
            huf_start       <= 1'b0;
            sf_start        <= 1'b0;
            sf_step_start   <= 1'b0;
            sf_step_stream  <= 2'd0;
            sf_step_sym     <= 6'd0;
            sf_step_cur_st  <= 7'd64;
            gen_tag         <= 5'd0;
            clear_idx       <= 11'd0;
            hash_inited     <= 1'b0;

            in_first_byte   <= 8'd0;
            scan_idx        <= 15'd0;

            ip              <= 15'd0;
            cur_lit_len     <= 15'd0;
            total_lits      <= 15'd0;
            lit_all_same    <= 1'b1;
            lit_first_byte  <= 8'd0;
            nb_seq          <= 12'd0;
            win0            <= 8'd0;
            win1            <= 8'd0;
            win2            <= 8'd0;
            win3            <= 8'd0;
            win_load_cnt    <= 3'd0;
            rep1            <= 15'd1;
            rep2            <= 15'd4;
            rep3            <= 15'd8;
            rep_a_off_r     <= 15'd0;
            rep_b_off_r     <= 15'd0;
            rep_c_off_r     <= 15'd0;
            rep_a_pos_r     <= 15'd0;
            rep_b_pos_r     <= 15'd0;
            rep_c_pos_r     <= 15'd0;
            rep_a_valid_r   <= 1'b0;
            rep_b_valid_r   <= 1'b0;
            rep_c_valid_r   <= 1'b0;
            cur_hash        <= 11'd0;
            cur_hash16      <= 16'd0;
            gen_tag16       <= 16'd0;
            sd_clr_idx      <= 16'd0;
            sd_head_q       <= 32'd0;
            sd_chain_prev_pos <= 15'd0;
            sd_chain_cnt    <= 5'd0;
            sd_req          <= 1'b0;
            sd_we           <= 1'b0;
            sd_addr         <= 17'd0;
            sd_wdata        <= 32'd0;
            saved_pos0      <= 15'd0;
            saved_pos1      <= 15'd0;
            saved_q0_ok     <= 1'b0;
            saved_q1_ok     <= 1'b0;
            sd_head_ok_r    <= 1'b0;
            cand_stage      <= 3'd0;
            cand_pos        <= 15'd0;
            cand_len        <= 15'd0;
            best_len        <= 15'd0;
            best_offset     <= 15'd0;
            best_is_rep     <= 1'b0;
            best_off_cls    <= 2'd3;
            cand_is_rep     <= 1'b0;
            cand_off_cls    <= 2'd3;
            lazy_active     <= 1'b0;
            lazy_depth      <= 1'b0;
            lazy_len        <= 15'd0;
            lazy_off        <= 15'd0;
            lazy_is_rep     <= 1'b0;
            lazy_lit        <= 8'd0;

            out_pos         <= 15'd0;
            blk_hdr_pos     <= 15'd0;
            blk_body_start  <= 15'd0;
            seq_modes_pos   <= 15'd0;
            hdr_step        <= 4'd0;
            cpy_idx         <= 15'd0;
            use_rle_block   <= 1'b0;

            seq_mode_ll     <= 2'd0;
            seq_mode_of     <= 2'd0;
            seq_mode_ml     <= 2'd0;
            seq_init_ll     <= 7'd64;
            seq_init_of     <= 7'd64;
            seq_init_ml     <= 7'd64;
            cstep_ret_state <= ST_IDLE;
            fse_seq_idx     <= 12'd0;
            fse_is_first    <= 1'b1;
            fse_ll          <= 15'd0;
            fse_mlb         <= 15'd0;
            fse_offb        <= 16'd0;
            fse_ll_code     <= 6'd0;
            fse_ll_bits     <= 5'd0;
            fse_ml_code     <= 6'd0;
            fse_ml_bits     <= 5'd0;
            fse_of_code     <= 6'd0;
            st_ll           <= 7'd64;
            st_ml           <= 7'd64;
            st_of           <= 7'd32;

            bit_acc         <= 32'd0;
            bit_cnt         <= 6'd0;
            draining        <= 1'b0;

            lit_wr_en       <= 1'b0;
            lit_wr_addr     <= 15'd0;
            lit_wr_data     <= 8'd0;
            out_wr_en       <= 1'b0;
            out_wr_addr     <= 15'd0;
            out_wr_data     <= 8'd0;
            hash_wr_en      <= 1'b0;
            hash_wr_addr    <= 11'd0;
            hash_wr_d0      <= 20'd0;
            hash_wr_d1      <= 20'd0;
            seq_wr_en       <= 1'b0;
            seq_wr_addr     <= 12'd0;
            seq_wr_data     <= 46'd0;
        end else begin
            // Default write enables low every cycle
            lit_wr_en     <= 1'b0;
            out_wr_en     <= 1'b0;
            hash_wr_en    <= 1'b0;
            seq_wr_en     <= 1'b0;
            huf_start     <= 1'b0;
            sf_start      <= 1'b0;
            sf_step_start <= 1'b0;

            // -----------------------------------------------------------------
            // Shared 1-byte/cycle Bitstream Drainer (runs whenever draining==1)
            // -----------------------------------------------------------------
            if (draining) begin
                if (bit_cnt >= 6'd8) begin
                    if (comp_overflow) begin
                        // Compressed block grew >= in_len; abort to Raw Block
                        draining <= 1'b0;
                        hdr_step <= 4'd0;
                        state    <= ST_RAW_HDR;
                    end else begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_wr_data <= bit_acc[7:0];
                        out_pos     <= out_pos + 15'd1;
                        bit_acc     <= {8'd0, bit_acc[31:8]};
                        bit_cnt     <= bit_cnt - 6'd8;
                        if (bit_cnt < 6'd16) begin
                            draining <= 1'b0;
                            state    <= drain_ret_state;
                        end
                    end
                end else begin
                    draining <= 1'b0;
                    state    <= drain_ret_state;
                end
            end else begin
                case (state)
                    // ---------------------------------------------------------
                    // IDLE: wait for start pulse
                    // ---------------------------------------------------------
                    ST_IDLE: begin
                        if (start) begin
                            done          <= 1'b0;
                            len_reg       <= in_len;
                            high_comp_reg <= high_comp;
                            lazy_active   <= 1'b0;
                            lazy_depth    <= 1'b0;
                            seq_mode_ll   <= 2'd0;
                            seq_mode_of   <= 2'd0;
                            seq_mode_ml   <= 2'd0;
                            scan_idx      <= 15'd0;
                            ip            <= 15'd0;
                            cur_lit_len   <= 15'd0;
                            total_lits    <= 15'd0;
                            lit_all_same  <= 1'b1;
                            lit_first_byte<= 8'd0;
                            nb_seq        <= 12'd0;
                            rep1          <= 15'd1;
                            rep2          <= 15'd4;
                            rep3          <= 15'd8;
                            out_pos       <= 15'd0;
                            hdr_step      <= 4'd0;
                            use_rle_block <= 1'b0;
                            bit_acc       <= 32'd0;
                            bit_cnt       <= 6'd0;

                            if (in_len == 15'd0) begin
                                // Empty frame -> 6B header + 3B empty raw block
                                state <= ST_HDR_WRITE;
                            end else if (USE_SDRAM_CHAINS) begin
                                if (gen_tag16 == 16'hFFFF) begin
                                    gen_tag16  <= 16'd1;
                                    sd_clr_idx <= 16'd0;
                                    sd_req     <= 1'b1;
                                    sd_we      <= 1'b1;
                                    sd_addr    <= 17'd0;
                                    sd_wdata   <= 32'd0;
                                    state      <= ST_SD_CLR_HEAD;
                                end else begin
                                    gen_tag16 <= gen_tag16 + 16'd1;
                                    state     <= ST_RLE_CHECK_RD;
                                end
                            end else if (!hash_inited || gen_tag == 5'd31) begin
                                gen_tag   <= 5'd1;
                                clear_idx <= 11'd0;
                                state     <= ST_CLEAR_HASH;
                            end else begin
                                gen_tag <= gen_tag + 5'd1;
                                state   <= ST_RLE_CHECK_RD;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Clear 64K-entry SDRAM head table (only on 16-bit gen_tag wrap)
                    // ---------------------------------------------------------
                    ST_SD_CLR_HEAD: begin
                        if (sd_ack) begin
                            if (sd_clr_idx == 16'hFFFF) begin
                                sd_req   <= 1'b0;
                                sd_we    <= 1'b0;
                                scan_idx <= 15'd0;
                                state    <= ST_RLE_CHECK_RD;
                            end else begin
                                sd_clr_idx <= sd_clr_idx + 16'd1;
                                sd_addr    <= {1'b0, sd_clr_idx + 16'd1};
                                sd_wdata   <= 32'd0;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Clear 2048-entry hash table (once on boot & every 31 hunks)
                    // ---------------------------------------------------------
                    ST_CLEAR_HASH: begin
                        hash_wr_en   <= 1'b1;
                        hash_wr_addr <= clear_idx;
                        hash_wr_d0   <= 20'd0;
                        hash_wr_d1   <= 20'd0;
                        if (clear_idx == 11'd2047) begin
                            hash_inited <= 1'b1;
                            scan_idx    <= 15'd0;
                            state       <= ST_RLE_CHECK_RD;
                        end else begin
                            clear_idx <= clear_idx + 11'd1;
                        end
                    end

                    // ---------------------------------------------------------
                    // Quick RLE pre-check (aborts on first mismatching byte!)
                    // For normal data this takes only ~2-5 cycles; for all-zero
                    // hunks it skips LZ77 completely and emits an 11B RLE frame!
                    // ---------------------------------------------------------
                    ST_RLE_CHECK_RD: begin
                        scan_idx <= 15'd1;
                        state    <= ST_RLE_CHECK;
                    end

                    ST_RLE_CHECK: begin
                        if (scan_idx == 15'd1) begin
                            in_first_byte <= in_a_q;
                            if (len_reg == 15'd1) begin
                                use_rle_block <= 1'b1;
                                state         <= ST_HDR_WRITE;
                            end else begin
                                scan_idx <= 15'd2;
                            end
                        end else begin
                            if (in_a_q != in_first_byte) begin
                                // Not uniform RLE -> proceed to LZ77 (or Raw if < 16 B)
                                if (len_reg < 15'd16) begin
                                    use_rle_block <= 1'b0;
                                    state         <= ST_HDR_WRITE;
                                end else begin
                                    ip           <= 15'd0;
                                    win_load_cnt <= 3'd0;
                                    state        <= ST_LZ_WIN_LOAD;
                                end
                            end else if (scan_idx == len_reg) begin
                                // Every byte matched in_first_byte!
                                use_rle_block <= 1'b1;
                                state         <= ST_HDR_WRITE;
                            end else begin
                                scan_idx <= scan_idx + 15'd1;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // LZ77 Pass 1: Load 4-byte window at ip..ip+3
                    //   win_load_cnt 0..4: full 4-byte window reload
                    //   win_load_cnt 5->4: 1-byte shift reload (only fetches win3)
                    // ---------------------------------------------------------
                    ST_LZ_WIN_LOAD: begin
                        if (win_load_cnt == 3'd5) begin
                            // Perform 1-byte window shift here (breaks hash_mem -> win0..2 DSP path!)
                            win0         <= win1;
                            win1         <= win2;
                            win2         <= win3;
                            win_load_cnt <= 3'd4;
                        end else begin
                            if (win_load_cnt == 3'd1) win0 <= in_a_q;
                            if (win_load_cnt == 3'd2) win1 <= in_a_q;
                            if (win_load_cnt == 3'd3) win2 <= in_a_q;
                            if (win_load_cnt == 3'd4) begin
                                win3  <= in_a_q;
                                state <= ST_LZ_HASH_CALC;
                            end else begin
                                win_load_cnt <= win_load_cnt + 3'd1;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Register 4-byte Knuth hash & Stage-1 repeat-offset values
                    // (breaks DSP -> M10K path and cur_lit_len -> win0 path!)
                    // ---------------------------------------------------------
                    ST_LZ_HASH_CALC: begin
                        cur_hash   <= win_hash;
                        cur_hash16 <= win_hash16;
                        if (eff_ll_gt0) begin
                            rep_a_off_r <= rep1;
                            rep_b_off_r <= rep2;
                            rep_c_off_r <= rep3;
                        end else begin
                            rep_a_off_r <= rep2;
                            rep_b_off_r <= rep3;
                            rep_c_off_r <= (rep1 > 15'd1) ? (rep1 - 15'd1) : 15'd0;
                        end
                        if (USE_SDRAM_CHAINS) begin
                            sd_req  <= 1'b1;
                            sd_we   <= 1'b0;
                            sd_addr <= {1'b0, win_hash16};
                            state   <= ST_SD_RD_HEAD;
                        end else begin
                            state   <= ST_LZ_HASH_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // SDRAM 64K-Bucket Hash Head Lookup & Linked Chain Update
                    // ---------------------------------------------------------
                    ST_SD_RD_HEAD: begin
                        rep_a_valid_r <= (rep_a_off_r >= 15'd1) && (ip >= rep_a_off_r);
                        rep_b_valid_r <= high_comp_reg && (rep_b_off_r >= 15'd1) &&
                                         (ip >= rep_b_off_r) && (rep_b_off_r != rep_a_off_r);
                        rep_c_valid_r <= high_comp_reg && (rep_c_off_r >= 15'd1) &&
                                         (ip >= rep_c_off_r) && (rep_c_off_r != rep_a_off_r) &&
                                         (rep_c_off_r != rep_b_off_r);
                        rep_a_pos_r   <= ip - rep_a_off_r;
                        rep_b_pos_r   <= ip - rep_b_off_r;
                        rep_c_pos_r   <= ip - rep_c_off_r;
                        if (sd_ack) begin
                            sd_head_q <= sd_rdata;
                            sd_req    <= 1'b1;
                            sd_we     <= 1'b1;
                            sd_addr   <= {1'b0, cur_hash16};
                            sd_wdata  <= {gen_tag16, 1'b1, ip};
                            state     <= ST_SD_WR_HEAD;
                        end
                    end

                    ST_SD_WR_HEAD: begin
                        if (sd_ack) begin
                            sd_req  <= 1'b1;
                            sd_we   <= 1'b1;
                            sd_addr <= {1'b1, 1'b0, ip};
                            if (sd_head_valid) begin
                                sd_wdata <= {gen_tag16, 1'b1, sd_head_q[14:0]};
                            end else begin
                                sd_wdata <= {gen_tag16, 1'b0, 15'd0};
                            end
                            state <= ST_SD_WR_CHAIN;
                        end
                    end

                    ST_SD_WR_CHAIN: begin
                        if (sd_ack) begin
                            sd_req <= 1'b0;
                            sd_we  <= 1'b0;
                            state  <= ST_LZ_HASH_DECIDE;
                        end
                    end

                    ST_SD_RD_CHAIN: begin
                        if (sd_ack) begin
                            sd_req <= 1'b0;
                            if (sd_rdata[31:16] == gen_tag16 && sd_rdata[15] &&
                                (sd_rdata[14:0] < sd_chain_prev_pos)) begin
                                cand_stage        <= 3'd4;
                                cand_pos          <= sd_rdata[14:0];
                                sd_chain_prev_pos <= sd_rdata[14:0];
                                sd_chain_cnt      <= sd_chain_cnt + 5'd1;
                                cand_len          <= 15'd0;
                                cand_is_rep       <= 1'b0;
                                state             <= ST_LZ_CAND_INIT;
                            end else begin
                                cand_stage <= 3'd5;
                                state      <= ST_LZ_CAND_PICK;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Issue hash lookup for registered cur_hash & Stage-2 rep checks
                    // ---------------------------------------------------------
                    ST_LZ_HASH_RD: begin
                        rep_a_valid_r <= (rep_a_off_r >= 15'd1) && (ip >= rep_a_off_r);
                        rep_b_valid_r <= high_comp_reg && (rep_b_off_r >= 15'd1) &&
                                         (ip >= rep_b_off_r) && (rep_b_off_r != rep_a_off_r);
                        rep_c_valid_r <= high_comp_reg && (rep_c_off_r >= 15'd1) &&
                                         (ip >= rep_c_off_r) && (rep_c_off_r != rep_a_off_r) &&
                                         (rep_c_off_r != rep_b_off_r);
                        rep_a_pos_r   <= ip - rep_a_off_r;
                        rep_b_pos_r   <= ip - rep_b_off_r;
                        rep_c_pos_r   <= ip - rep_c_off_r;
                        state         <= ST_LZ_HASH_DECIDE;
                    end

                    // ---------------------------------------------------------
                    // Latch hash way0/way1 & pre-register validity flags (breaks M10K/ip -> cand_pos!)
                    // ---------------------------------------------------------
                    ST_LZ_HASH_DECIDE: begin
                        if (!USE_SDRAM_CHAINS) begin
                            saved_pos0   <= hash_q0[14:0];
                            saved_pos1   <= hash_q1[14:0];
                            saved_q0_ok  <= (hash_q0[19:15] == gen_tag) && (hash_q0[14:0] < ip);
                            saved_q1_ok  <= (hash_q1[19:15] == gen_tag) && (hash_q1[14:0] < ip) &&
                                            (hash_q1[14:0] != hash_q0[14:0]);
                            hash_wr_en   <= 1'b1;
                            hash_wr_addr <= cur_hash;
                            hash_wr_d0   <= {gen_tag, ip};
                            // Shift old way0 into way1 if it belongs to current generation
                            hash_wr_d1   <= (hash_q0[19:15] == gen_tag) ? hash_q0 : 20'd0;
                        end else begin
                            sd_head_ok_r <= sd_head_valid;
                        end

                        best_len     <= 15'd0;
                        best_offset  <= 15'd0;
                        best_is_rep  <= 1'b0;
                        best_off_cls <= 2'd3;
                        sd_chain_cnt <= 5'd0;
                        cand_stage   <= 3'd0;
                        state        <= ST_LZ_CAND_PICK;
                    end

                    // ---------------------------------------------------------
                    // Candidate Match Extension (1 byte/cycle via dual-port in_mem)
                    // ---------------------------------------------------------
                    ST_LZ_CAND_INIT: begin
                        // Address ip+0 and cand_pos+0 issued this cycle; result ready next cycle
                        cand_len     <= 15'd0;
                        cand_off_cls <= cand_off_cls_w;
                        state        <= ST_LZ_CAND_CMP;
                    end

                    ST_LZ_CAND_CMP: begin
                        if ((ip + cand_len < len_reg) && (in_a_q == in_b_q)) begin
                            cand_len <= cand_len + 15'd1;
                            if (ip + cand_len + 15'd1 >= len_reg) begin
                                // Reached end of input buffer with full match
                                state <= ST_LZ_CAND_NEXT;
                            end
                        end else begin
                            state <= ST_LZ_CAND_NEXT;
                        end
                    end

                    ST_LZ_CAND_NEXT: begin
                        if (cand_beats_best) begin
                            best_len     <= cand_len;
                            best_offset  <= ip - cand_pos;
                            best_is_rep  <= cand_is_rep;
                            best_off_cls <= cand_off_cls;
                        end
                        state <= ST_LZ_CAND_PICK;
                    end

                    ST_LZ_CAND_PICK: begin
                        if (cand_stage < 3'd1 && rep_a_valid_r) begin
                            cand_stage  <= 3'd1;
                            cand_pos    <= rep_a_pos_r;
                            cand_len    <= 15'd0;
                            cand_is_rep <= 1'b1;
                            state       <= ST_LZ_CAND_INIT;
                        end else if (cand_stage < 3'd2 && best_len < early_cap && rep_b_valid_r) begin
                            cand_stage  <= 3'd2;
                            cand_pos    <= rep_b_pos_r;
                            cand_len    <= 15'd0;
                            cand_is_rep <= 1'b1;
                            state       <= ST_LZ_CAND_INIT;
                        end else if (cand_stage < 3'd3 && best_len < early_cap && rep_c_valid_r) begin
                            cand_stage  <= 3'd3;
                            cand_pos    <= rep_c_pos_r;
                            cand_len    <= 15'd0;
                            cand_is_rep <= 1'b1;
                            state       <= ST_LZ_CAND_INIT;
                        end else if (!USE_SDRAM_CHAINS && cand_stage < 3'd4 && best_len < early_cap &&
                                     saved_q0_ok) begin
                            cand_stage  <= 3'd4;
                            cand_pos    <= saved_pos0;
                            cand_len    <= 15'd0;
                            cand_is_rep <= 1'b0;
                            state       <= ST_LZ_CAND_INIT;
                        end else if (!USE_SDRAM_CHAINS && cand_stage < 3'd5 && best_len < early_cap &&
                                     saved_q1_ok) begin
                            cand_stage  <= 3'd5;
                            cand_pos    <= saved_pos1;
                            cand_len    <= 15'd0;
                            cand_is_rep <= 1'b0;
                            state       <= ST_LZ_CAND_INIT;
                        end else if (USE_SDRAM_CHAINS && cand_stage < 3'd4 && best_len < early_cap &&
                                     sd_head_ok_r) begin
                            cand_stage        <= 3'd4;
                            cand_pos          <= sd_head_q[14:0];
                            sd_chain_prev_pos <= sd_head_q[14:0];
                            sd_chain_cnt      <= 5'd1;
                            cand_len          <= 15'd0;
                            cand_is_rep       <= 1'b0;
                            state             <= ST_LZ_CAND_INIT;
                        end else if (USE_SDRAM_CHAINS && cand_stage == 3'd4 && best_len < early_cap &&
                                     sd_chain_cnt < sd_max_chain && sd_chain_prev_pos > 15'd0) begin
                            sd_req  <= 1'b1;
                            sd_we   <= 1'b0;
                            sd_addr <= {1'b1, 1'b0, sd_chain_prev_pos};
                            state   <= ST_SD_RD_CHAIN;
                        end else if (lazy_active) begin
                            if (best_len >= 15'd3 && new_beats_lazy) begin
                                // Match at ip+1 beats saved match -> emit lazy_lit!
                                lit_wr_en   <= 1'b1;
                                lit_wr_addr <= total_lits;
                                lit_wr_data <= lazy_lit;
                                if (total_lits == 15'd0) begin
                                    lit_first_byte <= lazy_lit;
                                    lit_all_same   <= 1'b1;
                                end else if (lazy_lit != lit_first_byte) begin
                                    lit_all_same   <= 1'b0;
                                end
                                total_lits  <= total_lits + 15'd1;
                                cur_lit_len <= cur_lit_len + 15'd1;
                                if (high_comp_reg && !lazy_depth && best_len < 15'd32 && (ip + 15'd5 <= len_reg)) begin
                                    // 2-step lazy (ZSTD_lazy2): probe ip+1 once more!
                                    lazy_depth   <= 1'b1;
                                    lazy_len     <= best_len;
                                    lazy_off     <= best_offset;
                                    lazy_is_rep  <= best_is_rep;
                                    lazy_lit     <= win0;
                                    ip           <= ip + 15'd1;
                                    win_load_cnt <= 3'd5;
                                    state        <= ST_LZ_WIN_LOAD;
                                end else begin
                                    lazy_active <= 1'b0;
                                    lazy_depth  <= 1'b0;
                                    state       <= ST_LZ_BACK_INIT;
                                end
                            end else begin
                                // Saved match at ip-1 wins -> restore ip-1 & emit saved match!
                                ip          <= ip - 15'd1;
                                best_len    <= lazy_len;
                                best_offset <= lazy_off;
                                lazy_active <= 1'b0;
                                lazy_depth  <= 1'b0;
                                state       <= ST_LZ_BACK_INIT;
                            end
                        end else if (best_len >= 15'd3) begin
                            if (high_comp_reg && best_len < 15'd32 && (ip + 15'd5 <= len_reg)) begin
                                // Lazy lookahead: save match at ip and check ip+1 for a longer match!
                                lazy_active  <= 1'b1;
                                lazy_depth   <= 1'b0;
                                lazy_len     <= best_len;
                                lazy_off     <= best_offset;
                                lazy_is_rep  <= best_is_rep;
                                lazy_lit     <= win0;
                                ip           <= ip + 15'd1;
                                win_load_cnt <= 3'd5;
                                state        <= ST_LZ_WIN_LOAD;
                            end else begin
                                state <= ST_LZ_BACK_INIT;
                            end
                        end else begin
                            // No match found -> emit win0 as literal & advance 1 byte
                            lit_wr_en   <= 1'b1;
                            lit_wr_addr <= total_lits;
                            lit_wr_data <= win0;
                            if (total_lits == 15'd0) begin
                                lit_first_byte <= win0;
                                lit_all_same   <= 1'b1;
                            end else if (win0 != lit_first_byte) begin
                                lit_all_same   <= 1'b0;
                            end
                            total_lits  <= total_lits + 15'd1;
                            cur_lit_len <= cur_lit_len + 15'd1;

                            if (ip + 15'd5 <= len_reg) begin
                                ip           <= ip + 15'd1;
                                win_load_cnt <= 3'd5;
                                state        <= ST_LZ_WIN_LOAD;
                            end else begin
                                ip    <= ip + 15'd1;
                                state <= ST_LZ_TAIL_RD;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Backward Match Extension into Preceding Literals (High mode)
                    // ---------------------------------------------------------
                    ST_LZ_BACK_INIT: begin
                        if (high_comp_reg && cur_lit_len > 15'd0 && ip > best_offset) begin
                            state <= ST_LZ_BACK_CMP;
                        end else begin
                            state <= ST_LZ_EMIT_SEQ;
                        end
                    end

                    ST_LZ_BACK_CMP: begin
                        if (in_a_q == in_b_q) begin
                            ip          <= ip - 15'd1;
                            cur_lit_len <= cur_lit_len - 15'd1;
                            total_lits  <= total_lits - 15'd1;
                            best_len    <= best_len + 15'd1;
                            if (cur_lit_len <= 15'd1 || ip <= (best_offset + 15'd1)) begin
                                state <= ST_LZ_EMIT_SEQ;
                            end
                        end else begin
                            state <= ST_LZ_EMIT_SEQ;
                        end
                    end

                    // ---------------------------------------------------------
                    // Emit Matched Sequence into seq_mem & Update Repeat Offsets
                    // ---------------------------------------------------------
                    ST_LZ_EMIT_SEQ: begin
                        seq_wr_en   <= 1'b1;
                        seq_wr_addr <= nb_seq;
                        seq_wr_data <= {cur_lit_len, (best_len - 15'd3), calc_off_base};
                        nb_seq      <= nb_seq + 12'd1;
                        cur_lit_len <= 15'd0;
                        rep1        <= next_rep1;
                        rep2        <= next_rep2;
                        rep3        <= next_rep3;

                        if ((ip + best_len + 15'd4 <= len_reg) && (nb_seq + 12'd1 < MAX_SEQS[11:0])) begin
                            ip           <= ip + best_len;
                            win_load_cnt <= 3'd0;
                            state        <= ST_LZ_WIN_LOAD;
                        end else begin
                            ip    <= ip + best_len;
                            state <= ST_LZ_TAIL_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Copy Remaining Trailing Bytes into lit_mem (1 byte/cycle)
                    // ---------------------------------------------------------
                    ST_LZ_TAIL_RD: begin
                        if (ip >= len_reg) begin
                            hdr_step <= 4'd0;
                            state    <= ST_HDR_WRITE;
                        end else begin
                            state <= ST_LZ_TAIL_CPY;
                        end
                    end

                    ST_LZ_TAIL_CPY: begin
                        lit_wr_en   <= 1'b1;
                        lit_wr_addr <= total_lits;
                        lit_wr_data <= in_a_q;
                        if (total_lits == 15'd0) begin
                            lit_first_byte <= in_a_q;
                            lit_all_same   <= 1'b1;
                        end else if (in_a_q != lit_first_byte) begin
                            lit_all_same   <= 1'b0;
                        end
                        total_lits <= total_lits + 15'd1;
                        ip         <= ip + 15'd1;
                        if (ip + 15'd1 >= len_reg) begin
                            hdr_step <= 4'd0;
                            state    <= ST_HDR_WRITE;
                        end
                    end

                    // ---------------------------------------------------------
                    // Write RFC 8878 Zstd Frame Header + 3-byte Block Header
                    // ---------------------------------------------------------
                    ST_HDR_WRITE: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_pos     <= out_pos + 15'd1;

                        case (hdr_step)
                            4'd0: begin out_wr_data <= 8'h28; hdr_step <= 4'd1; end
                            4'd1: begin out_wr_data <= 8'hB5; hdr_step <= 4'd2; end
                            4'd2: begin out_wr_data <= 8'h2F; hdr_step <= 4'd3; end
                            4'd3: begin out_wr_data <= 8'hFD; hdr_step <= 4'd4; end
                            4'd4: begin
                                // FHD: Single_Segment=1, FCS=00 (1B if <256) or 01 (2B if >=256)
                                out_wr_data <= (len_reg < 15'd256) ? 8'h20 : 8'h60;
                                hdr_step    <= 4'd5;
                            end
                            4'd5: begin
                                if (len_reg < 15'd256) begin
                                    out_wr_data <= len_reg[7:0];
                                    blk_hdr_pos <= out_pos + 15'd1;
                                    hdr_step    <= 4'd7; // skip 2nd FCS byte
                                end else begin
                                    out_wr_data <= fcs16_val[7:0];
                                    hdr_step    <= 4'd6;
                                end
                            end
                            4'd6: begin
                                out_wr_data <= fcs16_val[15:8];
                                blk_hdr_pos <= out_pos + 15'd1;
                                hdr_step    <= 4'd7;
                            end
                            4'd7: begin
                                // Block Header Byte 0: {blk_size[4:0], blk_type[1:0], last=1}
                                if (use_rle_block) begin
                                    out_wr_data <= {len_reg[4:0], 2'b01, 1'b1};
                                end else if (nb_seq == 12'd0 && !try_huf_lits) begin
                                    out_wr_data <= {len_reg[4:0], 2'b00, 1'b1};
                                end else begin
                                    out_wr_data <= 8'h00; // placeholder; backpatched in ST_BLK_FINISH
                                end
                                hdr_step <= 4'd8;
                            end
                            4'd8: begin
                                out_wr_data <= (use_rle_block || (nb_seq == 12'd0 && !try_huf_lits)) ? len_reg[12:5] : 8'h00;
                                hdr_step    <= 4'd9;
                            end
                            default: begin // 4'd9: Block Header Byte 2
                                out_wr_data    <= (use_rle_block || (nb_seq == 12'd0 && !try_huf_lits)) ? {6'd0, len_reg[14:13]} : 8'h00;
                                blk_body_start <= out_pos + 15'd1;
                                hdr_step       <= 4'd0;
                                cpy_idx        <= 15'd0;
                                if (use_rle_block) begin
                                    state <= ST_RLE_BLK_BODY;
                                end else if (try_huf_lits) begin
                                    huf_start <= 1'b1;
                                    state     <= ST_HUF_RUN;
                                end else if (nb_seq == 12'd0) begin
                                    state <= (len_reg == 15'd0) ? ST_DONE : ST_RAW_CPY_RD;
                                end else begin
                                    state <= ST_LIT_HDR;
                                end
                            end
                        endcase
                    end

                    // ---------------------------------------------------------
                    // Compressed Block: RFC 8878 Canonical Huffman Literals
                    // ---------------------------------------------------------
                    ST_HUF_RUN: begin
                        if (huf_done) begin
                            hdr_step <= 4'd0;
                            if (huf_ok) begin
                                out_pos <= huf_out_end;
                                state   <= ST_SEQ_HDR;
                            end else begin
                                out_pos <= blk_body_start;
                                if (nb_seq == 12'd0) begin
                                    state <= ST_RAW_HDR;
                                end else begin
                                    state <= ST_LIT_HDR;
                                end
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // RLE Block: emit 1 single repeated byte and finish!
                    // ---------------------------------------------------------
                    ST_RLE_BLK_BODY: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_wr_data <= in_first_byte;
                        out_pos     <= out_pos + 15'd1;
                        state       <= ST_DONE;
                    end

                    // ---------------------------------------------------------
                    // Compressed Block: Literals Section Header (Raw or RLE)
                    // ---------------------------------------------------------
                    ST_LIT_HDR: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_pos     <= out_pos + 15'd1;

                        if (total_lits < 15'd32) begin
                            // 1-byte header: {Regenerated_Size[4:0], Size_Format=0, ltype[1:0]}
                            out_wr_data <= {total_lits[4:0], 1'b0, lit_blk_type};
                            cpy_idx     <= 15'd0;
                            hdr_step    <= 4'd0;
                            if (total_lits == 15'd0) begin
                                state <= ST_SEQ_HDR;
                            end else if (lit_blk_type == 2'b01) begin
                                state <= ST_LIT_CPY; // emit single RLE literal byte
                            end else begin
                                state <= ST_LIT_CPY_RD;
                            end
                        end else if (total_lits < 15'd4096) begin
                            // 2-byte header: Size_Format=01, 12-bit Regenerated_Size
                            if (hdr_step == 4'd0) begin
                                out_wr_data <= {total_lits[3:0], 2'b01, lit_blk_type};
                                hdr_step    <= 4'd1;
                            end else begin
                                out_wr_data <= total_lits[11:4];
                                hdr_step    <= 4'd0;
                                cpy_idx     <= 15'd0;
                                state       <= (lit_blk_type == 2'b01) ? ST_LIT_CPY : ST_LIT_CPY_RD;
                            end
                        end else begin
                            // 3-byte header: Size_Format=11, 20-bit Regenerated_Size
                            if (hdr_step == 4'd0) begin
                                out_wr_data <= {total_lits[3:0], 2'b11, lit_blk_type};
                                hdr_step    <= 4'd1;
                            end else if (hdr_step == 4'd1) begin
                                out_wr_data <= total_lits[11:4];
                                hdr_step    <= 4'd2;
                            end else begin
                                out_wr_data <= {5'd0, total_lits[14:12]};
                                hdr_step    <= 4'd0;
                                cpy_idx     <= 15'd0;
                                state       <= (lit_blk_type == 2'b01) ? ST_LIT_CPY : ST_LIT_CPY_RD;
                            end
                        end
                    end

                    ST_LIT_CPY_RD: begin
                        state <= ST_LIT_CPY;
                    end

                    ST_LIT_CPY: begin
                        if (lit_blk_type == 2'b01) begin
                            // RLE literals: 1 byte payload
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= lit_first_byte;
                            out_pos     <= out_pos + 15'd1;
                            hdr_step    <= 4'd0;
                            state       <= ST_SEQ_HDR;
                        end else if (comp_overflow) begin
                            hdr_step <= 4'd0;
                            state    <= ST_RAW_HDR;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= lit_rd_q;
                            out_pos     <= out_pos + 15'd1;
                            cpy_idx     <= cpy_idx + 15'd1;
                            if (cpy_idx + 15'd1 >= total_lits) begin
                                hdr_step <= 4'd0;
                                state    <= ST_SEQ_HDR;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Compressed Block: Sequences Count + Modes Byte + Custom/RLE FSE
                    // ---------------------------------------------------------
                    ST_SEQ_HDR: begin
                        if (comp_overflow) begin
                            hdr_step <= 4'd0;
                            state    <= ST_RAW_HDR;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_pos     <= out_pos + 15'd1;

                            if (nb_seq == 12'd0) begin
                                // Huffman-only compressed block: 1 byte Number_of_Sequences = 0
                                out_wr_data <= 8'h00;
                                hdr_step    <= 4'd0;
                                state       <= ST_BLK_FINISH;
                            end else if (nb_seq < 12'd128) begin
                                if (hdr_step == 4'd0) begin
                                    out_wr_data <= {1'b0, nb_seq[6:0]};
                                    hdr_step    <= 4'd1;
                                end else begin
                                    out_wr_data   <= 8'h00; // Placeholder modes byte
                                    seq_modes_pos <= out_pos;
                                    hdr_step      <= 4'd0;
                                    if (high_comp_reg && nb_seq >= 12'd2) begin
                                        sf_start <= 1'b1;
                                        state    <= ST_SEQ_FSE_BUILD;
                                    end else begin
                                        seq_mode_ll  <= 2'd0;
                                        seq_mode_of  <= 2'd0;
                                        seq_mode_ml  <= 2'd0;
                                        fse_seq_idx  <= nb_seq - 12'd1;
                                        fse_is_first <= 1'b1;
                                        bit_acc      <= 32'd0;
                                        bit_cnt      <= 6'd0;
                                        state        <= ST_FSE_RD;
                                    end
                                end
                            end else begin
                                // 2-byte count: byte0 = (nb_seq >> 8) + 128, byte1 = nb_seq[7:0]
                                if (hdr_step == 4'd0) begin
                                    out_wr_data <= {4'd0, nb_seq[11:8]} + 8'd128;
                                    hdr_step    <= 4'd1;
                                end else if (hdr_step == 4'd1) begin
                                    out_wr_data <= nb_seq[7:0];
                                    hdr_step    <= 4'd2;
                                end else begin
                                    out_wr_data   <= 8'h00; // Placeholder modes byte
                                    seq_modes_pos <= out_pos;
                                    hdr_step      <= 4'd0;
                                    if (high_comp_reg) begin
                                        sf_start <= 1'b1;
                                        state    <= ST_SEQ_FSE_BUILD;
                                    end else begin
                                        seq_mode_ll  <= 2'd0;
                                        seq_mode_of  <= 2'd0;
                                        seq_mode_ml  <= 2'd0;
                                        fse_seq_idx  <= nb_seq - 12'd1;
                                        fse_is_first <= 1'b1;
                                        bit_acc      <= 32'd0;
                                        bit_cnt      <= 6'd0;
                                        state        <= ST_FSE_RD;
                                    end
                                end
                            end
                        end
                    end

                    ST_SEQ_FSE_BUILD: begin
                        if (sf_done) begin
                            if (sf_overflow) begin
                                hdr_step <= 4'd0;
                                state    <= ST_RAW_HDR;
                            end else begin
                                out_pos     <= sf_out_pos_out;
                                seq_mode_ll <= sf_mode_ll;
                                seq_mode_of <= sf_mode_of;
                                seq_mode_ml <= sf_mode_ml;
                                seq_init_ll <= sf_init_ll;
                                seq_init_of <= sf_init_of;
                                seq_init_ml <= sf_init_ml;
                                state       <= ST_SEQ_MODES_PATCH;
                            end
                        end
                    end

                    ST_SEQ_MODES_PATCH: begin
                        out_wr_en    <= 1'b1;
                        out_wr_addr  <= seq_modes_pos;
                        out_wr_data  <= {seq_mode_ll, seq_mode_of, seq_mode_ml, 2'b00};
                        fse_seq_idx  <= nb_seq - 12'd1;
                        fse_is_first <= 1'b1;
                        bit_acc      <= 32'd0;
                        bit_cnt      <= 6'd0;
                        state        <= ST_FSE_RD;
                    end

                    // ---------------------------------------------------------
                    // Reverse FSE Sequence Bitstream (Predefined / RLE / Custom FSE-64)
                    // ---------------------------------------------------------
                    ST_FSE_RD: begin
                        // seq_rd_addr == fse_seq_idx; BRAM output ready next cycle
                        state <= ST_FSE_LATCH;
                    end

                    ST_FSE_LATCH: begin
                        fse_ll      <= seq_rd_q[45:31];
                        fse_mlb     <= seq_rd_q[30:16];
                        fse_offb    <= seq_rd_q[15:0];
                        fse_ll_code <= latched_ll_map[5:0];
                        fse_ll_bits <= latched_ll_map[10:6];
                        fse_ml_code <= latched_ml_map[5:0];
                        fse_ml_bits <= latched_ml_map[10:6];
                        fse_of_code <= latched_of_code;

                        if (fse_is_first) begin
                            // First encoded sequence (nbSeq-1): init FSE states, emit extra bits only
                            st_ml        <= (seq_mode_ml == 2'b10) ? seq_init_ml : fse_ml_init_state(latched_ml_map[5:0]);
                            st_of        <= (seq_mode_of == 2'b10) ? seq_init_of : {1'b0, fse_of_init_state(latched_of_code)};
                            st_ll        <= (seq_mode_ll == 2'b10) ? seq_init_ll : fse_ll_init_state(latched_ll_map[5:0]);
                            fse_is_first <= 1'b0;
                            state        <= ST_FSE_EX_LL;
                        end else begin
                            // Subsequent sequences (nbSeq-2 .. 0): FSE encode OF -> ML -> LL, then extras
                            state <= ST_FSE_STEP_OF;
                        end
                    end

                    ST_FSE_STEP_OF: begin
                        if (seq_mode_of == 2'b01) begin
                            // RLE mode: 0 bits
                            state <= ST_FSE_STEP_ML;
                        end else if (seq_mode_of == 2'b10) begin
                            sf_step_start   <= 1'b1;
                            sf_step_stream  <= 2'd1;
                            sf_step_sym     <= fse_of_code;
                            sf_step_cur_st  <= st_of;
                            cstep_ret_state <= ST_FSE_STEP_ML;
                            state           <= ST_FSE_CSTEP_WAIT;
                        end else begin
                            bit_acc <= bit_acc | ({16'd0, mask_low16({9'd0, st_of}, {2'd0, step_of_res[8:6]})} << bit_cnt);
                            bit_cnt <= bit_cnt + {3'd0, step_of_res[8:6]};
                            st_of   <= {1'b0, step_of_res[5:0]};
                            if ((bit_cnt + {3'd0, step_of_res[8:6]}) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_STEP_ML;
                            end else begin
                                state <= ST_FSE_STEP_ML;
                            end
                        end
                    end

                    ST_FSE_STEP_ML: begin
                        if (seq_mode_ml == 2'b01) begin
                            state <= ST_FSE_STEP_LL;
                        end else if (seq_mode_ml == 2'b10) begin
                            sf_step_start   <= 1'b1;
                            sf_step_stream  <= 2'd2;
                            sf_step_sym     <= fse_ml_code;
                            sf_step_cur_st  <= st_ml;
                            cstep_ret_state <= ST_FSE_STEP_LL;
                            state           <= ST_FSE_CSTEP_WAIT;
                        end else begin
                            bit_acc <= bit_acc | ({16'd0, mask_low16({9'd0, st_ml}, {2'd0, step_ml_res[9:7]})} << bit_cnt);
                            bit_cnt <= bit_cnt + {3'd0, step_ml_res[9:7]};
                            st_ml   <= step_ml_res[6:0];
                            if ((bit_cnt + {3'd0, step_ml_res[9:7]}) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_STEP_LL;
                            end else begin
                                state <= ST_FSE_STEP_LL;
                            end
                        end
                    end

                    ST_FSE_STEP_LL: begin
                        if (seq_mode_ll == 2'b01) begin
                            state <= ST_FSE_EX_LL;
                        end else if (seq_mode_ll == 2'b10) begin
                            sf_step_start   <= 1'b1;
                            sf_step_stream  <= 2'd0;
                            sf_step_sym     <= fse_ll_code;
                            sf_step_cur_st  <= st_ll;
                            cstep_ret_state <= ST_FSE_EX_LL;
                            state           <= ST_FSE_CSTEP_WAIT;
                        end else begin
                            bit_acc <= bit_acc | ({16'd0, mask_low16({9'd0, st_ll}, {2'd0, step_ll_res[9:7]})} << bit_cnt);
                            bit_cnt <= bit_cnt + {3'd0, step_ll_res[9:7]};
                            st_ll   <= step_ll_res[6:0];
                            if ((bit_cnt + {3'd0, step_ll_res[9:7]}) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_EX_LL;
                            end else begin
                                state <= ST_FSE_EX_LL;
                            end
                        end
                    end

                    ST_FSE_CSTEP_WAIT: begin
                        if (sf_step_done) begin
                            bit_acc <= bit_acc | ({16'd0, mask_low16({9'd0, sf_step_cur_st}, {2'd0, sf_step_nb})} << bit_cnt);
                            bit_cnt <= bit_cnt + {3'd0, sf_step_nb};
                            if      (sf_step_stream == 2'd0) st_ll <= sf_step_next_st;
                            else if (sf_step_stream == 2'd1) st_of <= sf_step_next_st;
                            else                             st_ml <= sf_step_next_st;
                            if ((bit_cnt + {3'd0, sf_step_nb}) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= cstep_ret_state;
                            end else begin
                                state <= cstep_ret_state;
                            end
                        end
                    end

                    ST_FSE_EX_LL: begin
                        bit_acc <= bit_acc | ({16'd0, mask_low16({1'b0, fse_ll}, fse_ll_bits)} << bit_cnt);
                        bit_cnt <= bit_cnt + {1'b0, fse_ll_bits};
                        if ((bit_cnt + {1'b0, fse_ll_bits}) >= 6'd8) begin
                            draining        <= 1'b1;
                            drain_ret_state <= ST_FSE_EX_ML;
                        end else begin
                            state <= ST_FSE_EX_ML;
                        end
                    end

                    ST_FSE_EX_ML: begin
                        bit_acc <= bit_acc | ({16'd0, mask_low16({1'b0, fse_mlb}, fse_ml_bits)} << bit_cnt);
                        bit_cnt <= bit_cnt + {1'b0, fse_ml_bits};
                        if ((bit_cnt + {1'b0, fse_ml_bits}) >= 6'd8) begin
                            draining        <= 1'b1;
                            drain_ret_state <= ST_FSE_EX_OF;
                        end else begin
                            state <= ST_FSE_EX_OF;
                        end
                    end

                    ST_FSE_EX_OF: begin
                        bit_acc <= bit_acc | ({16'd0, mask_low16(fse_offb, fse_of_nb)} << bit_cnt);
                        bit_cnt <= bit_cnt + {1'b0, fse_of_nb};
                        if (fse_seq_idx != 12'd0) begin
                            fse_seq_idx <= fse_seq_idx - 12'd1;
                        end
                        if ((bit_cnt + {1'b0, fse_of_nb}) >= 6'd8) begin
                            draining        <= 1'b1;
                            drain_ret_state <= next_after_of_st;
                        end else begin
                            state <= next_after_of_st;
                        end
                    end

                    // Final FSE state flushes: ML (0/6b) -> OF (0/5/6b) -> LL (0/6b) -> sentinel 1 (1b)
                    ST_FSE_FLUSH_ML: begin
                        if (seq_mode_ml == 2'b01) begin
                            state <= ST_FSE_FLUSH_OF;
                        end else begin
                            bit_acc <= bit_acc | ({26'd0, st_ml[5:0]} << bit_cnt);
                            bit_cnt <= bit_cnt + 6'd6;
                            if ((bit_cnt + 6'd6) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_FLUSH_OF;
                            end else begin
                                state <= ST_FSE_FLUSH_OF;
                            end
                        end
                    end

                    ST_FSE_FLUSH_OF: begin
                        if (seq_mode_of == 2'b01) begin
                            state <= ST_FSE_FLUSH_LL;
                        end else if (seq_mode_of == 2'b10) begin
                            bit_acc <= bit_acc | ({26'd0, st_of[5:0]} << bit_cnt);
                            bit_cnt <= bit_cnt + 6'd6;
                            if ((bit_cnt + 6'd6) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_FLUSH_LL;
                            end else begin
                                state <= ST_FSE_FLUSH_LL;
                            end
                        end else begin
                            bit_acc <= bit_acc | ({27'd0, st_of[4:0]} << bit_cnt);
                            bit_cnt <= bit_cnt + 6'd5;
                            if ((bit_cnt + 6'd5) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_FLUSH_LL;
                            end else begin
                                state <= ST_FSE_FLUSH_LL;
                            end
                        end
                    end

                    ST_FSE_FLUSH_LL: begin
                        if (seq_mode_ll == 2'b01) begin
                            state <= ST_FSE_SENTINEL;
                        end else begin
                            bit_acc <= bit_acc | ({26'd0, st_ll[5:0]} << bit_cnt);
                            bit_cnt <= bit_cnt + 6'd6;
                            if ((bit_cnt + 6'd6) >= 6'd8) begin
                                draining        <= 1'b1;
                                drain_ret_state <= ST_FSE_SENTINEL;
                            end else begin
                                state <= ST_FSE_SENTINEL;
                            end
                        end
                    end

                    ST_FSE_SENTINEL: begin
                        // Append 1-bit endMark (BIT_closeCStream)
                        bit_acc <= bit_acc | (32'd1 << bit_cnt);
                        bit_cnt <= bit_cnt + 6'd1;
                        if ((bit_cnt + 6'd1) >= 6'd8) begin
                            draining        <= 1'b1;
                            drain_ret_state <= ST_FSE_DRAIN_LAST;
                        end else begin
                            state <= ST_FSE_DRAIN_LAST;
                        end
                    end

                    ST_FSE_DRAIN_LAST: begin
                        if (bit_cnt > 6'd0) begin
                            if (comp_overflow) begin
                                hdr_step <= 4'd0;
                                state    <= ST_RAW_HDR;
                            end else begin
                                out_wr_en   <= 1'b1;
                                out_wr_addr <= out_pos;
                                out_wr_data <= bit_acc[7:0];
                                out_pos     <= out_pos + 15'd1;
                                bit_cnt     <= 6'd0;
                                hdr_step    <= 4'd0;
                                state       <= ST_BLK_FINISH;
                            end
                        end else begin
                            hdr_step <= 4'd0;
                            state    <= ST_BLK_FINISH;
                        end
                    end

                    // ---------------------------------------------------------
                    // Backpatch 3-byte Compressed Block Header (or fallback to Raw)
                    // ---------------------------------------------------------
                    ST_BLK_FINISH: begin
                        if (comp_overflow) begin
                            hdr_step <= 4'd0;
                            state    <= ST_RAW_HDR;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= blk_hdr_pos + {11'd0, hdr_step};
                            case (hdr_step)
                                4'd0: begin
                                    out_wr_data <= {cur_blk_bytes[4:0], 2'b10, 1'b1};
                                    hdr_step    <= 4'd1;
                                end
                                4'd1: begin
                                    out_wr_data <= cur_blk_bytes[12:5];
                                    hdr_step    <= 4'd2;
                                end
                                default: begin
                                    out_wr_data <= {5'd0, cur_blk_bytes[15:13]};
                                    state       <= ST_DONE;
                                end
                            endcase
                        end
                    end

                    // ---------------------------------------------------------
                    // Raw Block Fallback (rewrite 3-byte header + copy in_mem)
                    // ---------------------------------------------------------
                    ST_RAW_HDR: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= blk_hdr_pos + {11'd0, hdr_step};
                        case (hdr_step)
                            4'd0: begin
                                out_wr_data <= {len_reg[4:0], 2'b00, 1'b1};
                                hdr_step    <= 4'd1;
                            end
                            4'd1: begin
                                out_wr_data <= len_reg[12:5];
                                hdr_step    <= 4'd2;
                            end
                            default: begin
                                out_wr_data <= {6'd0, len_reg[14:13]};
                                out_pos     <= blk_body_start;
                                cpy_idx     <= 15'd0;
                                state       <= (len_reg == 15'd0) ? ST_DONE : ST_RAW_CPY_RD;
                            end
                        endcase
                    end

                    ST_RAW_CPY_RD: begin
                        state <= ST_RAW_CPY;
                    end

                    ST_RAW_CPY: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_wr_data <= in_a_q;
                        out_pos     <= out_pos + 15'd1;
                        cpy_idx     <= cpy_idx + 15'd1;
                        if (cpy_idx + 15'd1 >= len_reg) begin
                            state <= ST_DONE;
                        end
                    end

                    // ---------------------------------------------------------
                    // DONE: latch out_len, assert done, return to IDLE
                    // ---------------------------------------------------------
                    ST_DONE: begin
                        out_len <= {1'b0, out_pos};
                        done    <= 1'b1;
                        state   <= ST_IDLE;
                    end

                    default: state <= ST_IDLE;
                endcase
            end
        end
    end

endmodule
