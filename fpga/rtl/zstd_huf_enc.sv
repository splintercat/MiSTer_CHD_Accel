// =============================================================================
// zstd_huf_enc.sv — Pipelined, Low-Area RFC 8878 Canonical Huffman Encoder
//
// Target: Intel Cyclone V SE (MiSTer FPGA / SuperStation One) @ 100 MHz
// Footprint: 3 M10K BRAMs + ~800 ALMs per lane (12 M10Ks across all 4 lanes!)
//
// Timing & Area Architecture (v1.8.1 100 MHz Timing-Clean Design):
//   - Time-multiplexes ram2 (512 x 9b M10K) for BOTH tree depths AND the
//     64-entry FSE weight tables (fse_tbl_sym + fse_state_tbl), eliminating
//     large register arrays and 64-to-1 muxes.
//   - Single shared 24-bit 3-bit-shift registered bit-pusher (H_BIT_PUSH) used
//     by NCount, FSE weight stream, and 4-stream/1-stream Huffman bitstreams.
//   - Registered serial scans for Kraft repair (Horner's rule, zero barrel
//     shifters) and weight-norm max-finder (eliminates 12-deep compare chain).
//   - Registered FSE encode pipeline (zero BRAM-to-mux-to-shift-to-mux paths).
// =============================================================================
`timescale 1ns/1ps

module zstd_huf_enc (
    input  logic        clk,
    input  logic        rst_n,

    input  logic        start,
    input  logic [14:0] total_lits,
    input  logic [14:0] out_base,

    // Read port into lane's lit_mem
    output logic [14:0] lit_rd_addr,
    input  logic [7:0]  lit_rd_data,

    // Write port into lane's out_mem
    output logic        out_wr_en,
    output logic [14:0] out_wr_addr,
    output logic [7:0]  out_wr_data,

    output logic        done,
    output logic        ok,
    output logic [14:0] out_end
);

    // =========================================================================
    // 3 On-Chip M10K BRAMs (time-multiplexed across phases)
    //   ram0 (256 x 23b): hist -> radix ping-pong -> node weights -> code table
    //   ram1 (256 x 23b): active leaves / radix ping-pong / sorted leaves
    //   ram2 (512 x  9b): tree parent/depth (Phase 3) -> FSE tables (Phase 6:
    //                     [0..63] = fse_tbl_sym, [64..127] = fse_state_tbl)
    // =========================================================================
    (* ramstyle = "M10K" *) logic [22:0] ram0 [0:255];
    logic        r0_we;
    logic [7:0]  r0_wa, r0_ra;
    logic [22:0] r0_wd, r0_q;
    always_ff @(posedge clk) begin
        if (r0_we) ram0[r0_wa] <= r0_wd;
        r0_q <= ram0[r0_ra];
    end

    (* ramstyle = "M10K" *) logic [22:0] ram1 [0:255];
    logic        r1_we;
    logic [7:0]  r1_wa, r1_ra;
    logic [22:0] r1_wd, r1_q;
    always_ff @(posedge clk) begin
        if (r1_we) ram1[r1_wa] <= r1_wd;
        r1_q <= ram1[r1_ra];
    end

    (* ramstyle = "M10K" *) logic [8:0] ram2 [0:511];
    logic        r2_we;
    logic [8:0]  r2_wa, r2_ra;
    logic [8:0]  r2_wd, r2_q;
    always_ff @(posedge clk) begin
        if (r2_we) ram2[r2_wa] <= r2_wd;
        r2_q <= ram2[r2_ra];
    end

    // =========================================================================
    // Helper Functions
    // =========================================================================
    /* verilator lint_off UNUSED */
    function automatic logic [2:0] highbit6(input logic [5:0] v);
        begin
            if      (v[5]) highbit6 = 3'd5;
            else if (v[4]) highbit6 = 3'd4;
            else if (v[3]) highbit6 = 3'd3;
            else if (v[2]) highbit6 = 3'd2;
            else if (v[1]) highbit6 = 3'd1;
            else           highbit6 = 3'd0;
        end
    endfunction

    function automatic logic [15:0] mask_lo16(input logic [15:0] v, input logic [3:0] nb);
        logic [16:0] m;
        begin
            m = (17'd1 << nb) - 17'd1;
            mask_lo16 = v & m[15:0];
        end
    endfunction
    /* verilator lint_on UNUSED */

    // =========================================================================
    // FSM States (7-bit encoding -> room for clean 1-cycle pipeline stages)
    // =========================================================================
    typedef enum logic [6:0] {
        H_IDLE            = 7'd0,
        H_CLR_HIST        = 7'd1,
        H_HIST_RD         = 7'd2,
        H_HIST_LD         = 7'd3,
        H_HIST_WR         = 7'd4,
        H_PACK_RD         = 7'd5,
        H_PACK_WR         = 7'd6,

        // 4-pass 4-bit radix sort on ram1 <-> ram0 (result ends in ram1)
        H_RDX_INIT        = 7'd7,
        H_RDX_CNT_RD      = 7'd8,
        H_RDX_CNT_ACC     = 7'd9,
        H_RDX_PREFIX      = 7'd10,
        H_RDX_SCT_RD      = 7'd11,
        H_RDX_SCT_WR      = 7'd12,

        // 2-queue optimal Huffman tree build
        H_TREE_RD         = 7'd13,
        H_TREE_PICK       = 7'd14,
        H_TREE_WR_NODE    = 7'd15,

        // Top-down depth calculation
        H_DEP_INT_P       = 7'd16,
        H_DEP_INT_D       = 7'd17,
        H_DEP_INT_D2      = 7'd18,
        H_DEP_INT_W       = 7'd19,
        H_DEP_LEAF_P      = 7'd20,
        H_DEP_LEAF_D      = 7'd21,
        H_DEP_LEAF_D2     = 7'd22,
        H_DEP_LEAF_LAT    = 7'd82,
        H_DEP_LEAF_ACC    = 7'd23,

        // Pipelined Kraft sum & maxBits <= 11 repair (zero barrel shifters!)
        H_KRAFT_INIT      = 7'd24,
        H_KRAFT_SUM       = 7'd25,
        H_KRAFT_CHK       = 7'd26,
        H_KRAFT_DEC_SCAN  = 7'd27,
        H_KRAFT_DEC_APPLY = 7'd28,
        H_KRAFT_INC_SCAN  = 7'd29,
        H_KRAFT_INC_APPLY = 7'd30,
        H_KRAFT_MAX       = 7'd31,

        // Assign bitlengths & canonical codes into ram0[sym]
        H_CLR_CODE        = 7'd32,
        H_ASGN_RD         = 7'd33,
        H_ASGN_LAT        = 7'd83,
        H_ASGN_WR         = 7'd34,
        H_CANON_INIT      = 7'd35,
        H_CANON_RD        = 7'd36,
        H_CANON_WR        = 7'd37,

        // Tree header: weight normalization (serial shift-sub + serial max-scan)
        H_WT_DECIDE       = 7'd38,
        H_WT_NORM_LOAD    = 7'd39,
        H_WT_NORM_STEP    = 7'd40,
        H_WT_NORM_FIND    = 7'd41,
        H_WT_NORM_FIX     = 7'd42,

        // Pipelined FSE NCount writer
        H_NC_INIT         = 7'd43,
        H_NC_ZERO_RUN     = 7'd44,
        H_NC_LOAD         = 7'd45,
        H_NC_SYM          = 7'd46,
        H_NC_NORM         = 7'd47,
        H_NC_FLUSH        = 7'd48,

        // FSE CTable in ram2[0..127]
        H_FSE_SPREAD_INIT = 7'd49,
        H_FSE_SPREAD      = 7'd50,
        H_FSE_TBL_RD      = 7'd51,
        H_FSE_TBL_WR      = 7'd52,
        H_FSE_TT_BUILD    = 7'd53,
        H_FSE_TT_BUILD2   = 7'd54,

        // Pipelined 2-state interleaved reverse FSE encoder
        H_FSE_ENC_INIT_RD = 7'd55,
        H_FSE_ENC_INIT_LD = 7'd56,
        H_FSE_ENC_INIT_R2 = 7'd57,
        H_FSE_ENC_INIT    = 7'd58,
        H_FSE_ENC_RD      = 7'd59,
        H_FSE_ENC_LD      = 7'd60,
        H_FSE_ENC_CALC1   = 7'd61,
        H_FSE_ENC_CALC2   = 7'd62,
        H_FSE_ENC_CALC3   = 7'd81,
        H_FSE_ENC_R2      = 7'd63,
        H_FSE_ENC_STEP    = 7'd64,
        H_FSE_ENC_FLUSH   = 7'd65,
        H_FSE_ENC_FINISH  = 7'd66,

        // Direct 4-bit weights emitter
        H_WT_DIRECT_RD0   = 7'd67,
        H_WT_DIRECT_RD1   = 7'd68,
        H_WT_DIRECT_WR    = 7'd69,

        // 4-stream / 1-stream Huffman bitstream emission
        H_STRM_INIT       = 7'd70,
        H_STRM_RD_LIT     = 7'd71,
        H_STRM_RD_CODE    = 7'd72,
        H_STRM_PUSH       = 7'd73,
        H_STRM_CLOSE      = 7'd74,
        H_STRM_DRAIN      = 7'd75,

        // Shared single registered 24-bit bit-pusher
        H_BIT_PUSH        = 7'd76,

        // Backpatch jump table + literals header & finish
        H_PATCH_JT        = 7'd77,
        H_PATCH_HDR       = 7'd78,
        H_DONE_OK         = 7'd79,
        H_DONE_FAIL       = 7'd80
    } hstate_t;

    hstate_t st, drain_ret;

    // =========================================================================
    // Working Registers
    // =========================================================================
    logic [14:0] lits_reg;
    logic [14:0] base_reg;
    logic [14:0] scan_i;
    logic [7:0]  cur_sym;
    logic [8:0]  idx9;
    logic [8:0]  n_sym;        // 0..256 active symbols
    logic [7:0]  max_sym;      // highest active byte value (0..255)

    // Radix sort
    logic [1:0]  rdx_pass;
    logic [8:0]  rdx_cnt [0:15];
    logic [8:0]  rdx_acc;
    logic [3:0]  rdx_b;

    // Huffman tree build
    logic [8:0]  leaf_rd;
    logic [8:0]  node_rd;
    logic [8:0]  node_wr;
    logic [8:0]  root_idx;
    logic        child_sel;
    logic [15:0] w_acc;

    // Depth & Kraft repair
    logic [8:0]  dep_idx;
    logic [8:0]  dep_parent;
    logic [3:0]  dep_d_r;
    logic [7:0]  asgn_sym_r;
    logic [14:0] asgn_freq_r;
    logic [8:0]  bl_count [0:15];
    logic [8:0]  bl_rem   [0:15];
    logic [13:0] kraft_sum;
    logic [13:0] kraft_def;
    logic [13:0] k_pow2;
    logic [3:0]  max_nbits;
    logic [3:0]  cur_d;
    logic [18:0] est_bits;
    logic [10:0] val_per_rank [0:15];

    // Weight FSE (12 symbols 0..11, tableLog = 6 -> 64 states)
    logic [8:0]  wcnt     [0:11];
    logic [6:0]  wnorm    [0:11];
    logic [3:0]  w_sym;
    logic [7:0]  wnorm_sum;
    logic [3:0]  max_w_sym;
    logic [6:0]  max_w_val;
    logic [15:0] div_rem;
    logic [15:0] div_sub;
    logic [6:0]  div_quot;
    logic [3:0]  div_bit;
    logic [7:0]  wt_size;      // == max_sym (1..255)

    // FSE NCount writer
    logic [6:0]  nc_rem;       // starts 65
    logic [6:0]  nc_thresh;    // starts 64
    logic [3:0]  nc_nbbits;    // starts 7
    logic        nc_prev0;
    logic [3:0]  nc_sym;
    logic [3:0]  nc_zrun;
    logic [6:0]  nc_w_reg;
    logic [7:0]  nc_max_reg;

    // FSE CTable (only 12-entry symbol tables in FFs; 64-entry tables live in ram2!)
    logic [6:0]  fse_cumul    [0:12];
    logic [6:0]  fse_cstart   [0:11];
    logic [2:0]  fse_max_nb   [0:11];
    logic [7:0]  fse_min_st   [0:11];
    logic signed [7:0] fse_d_fs [0:11];
    logic [5:0]  fse_pos;
    logic [6:0]  fse_occ;
    logic [6:0]  fse_c1, fse_c2;
    logic [7:0]  fse_idx;
    logic [1:0]  fse_init_step;
    logic        fse_which;    // 0 -> C2, 1 -> C1
    logic [1:0]  fse_flush_step;
    logic [3:0]  dir_hi_nib;

    // Pipelined FSE encode registers
    logic [3:0]  fse_w_reg;
    logic [6:0]  fse_st_reg;
    logic [2:0]  fse_nb_reg;
    logic [2:0]  fse_maxnb_reg;
    logic [7:0]  fse_minst_reg;
    logic signed [7:0] fse_dfs_reg;
    logic [5:0]  fse_tidx_reg;
    logic [5:0]  fse_init_cstart;
    logic        fse_from_init;
    logic [2:0]  tt_maxnb_reg;

    // Output & shared bit-pusher registers
    logic [14:0] out_pos;
    logic [14:0] tree_hdr_pos;
    logic [14:0] jt_pos;
    logic [2:0]  lit_hdr_len;
    logic        use_4stream;
    logic [1:0]  strm_idx;
    logic [14:0] strm_lo, strm_hi, strm_k;
    logic [14:0] strm_start_out;
    logic [15:0] strm_len [0:3];
    logic [2:0]  patch_step;

    logic [23:0] bit_acc;
    logic [4:0]  bit_cnt;
    logic [15:0] push_val;
    logic [3:0]  push_nb;
    logic        draining;

    // =========================================================================
    // Simple Combinational Helpers (short depth, zero chained adders/muxes!)
    // =========================================================================
    logic [22:0] rdx_src_q;
    logic [3:0]  rdx_nib;
    always_comb begin
        rdx_src_q = rdx_pass[0] ? r0_q : r1_q;
        case (rdx_pass)
            2'd0: rdx_nib = rdx_src_q[11:8];
            2'd1: rdx_nib = rdx_src_q[15:12];
            2'd2: rdx_nib = rdx_src_q[19:16];
            2'd3: rdx_nib = {1'b0, rdx_src_q[22:20]};
        endcase
    end

    // Registered-input NCount step helpers (operates on registered nc_w_reg & nc_max_reg!)
    wire [7:0] nc_cnt_plus1 = {1'b0, nc_w_reg} + 8'd1;
    wire [7:0] nc_emit_val  = (nc_cnt_plus1 >= {1'b0, nc_thresh}) ? (nc_cnt_plus1 + nc_max_reg) : nc_cnt_plus1;
    wire [3:0] nc_emit_bits = (nc_cnt_plus1 < nc_max_reg) ? (nc_nbbits - 4'd1) : nc_nbbits;

    // Registered-input FSE shift & index helper (operates on registered fse_st_reg, fse_nb_reg, fse_dfs_reg!)
    wire [6:0] fse_sh_st = fse_st_reg >> fse_nb_reg;
    /* verilator lint_off UNUSED */
    wire signed [7:0] fse_tidx_s = $signed({1'b0, fse_sh_st}) + fse_dfs_reg;
    /* verilator lint_on UNUSED */

    // Single masked push value (operates on registered push_val & push_nb!)
    wire [15:0] push_masked = mask_lo16(push_val, push_nb);

    // Literals header bit packing
    wire [14:0] comp_sz      = out_pos - tree_hdr_pos;
    wire [14:0] raw_lit_tot  = lits_reg + ((lits_reg < 15'd32) ? 15'd1 : (lits_reg < 15'd4096) ? 15'd2 : 15'd3);
    wire [14:0] huf_lit_tot  = out_pos - base_reg;
    wire        huf_overflow = (huf_lit_tot >= raw_lit_tot);
    wire [14:0] seg_size     = (lits_reg + 15'd3) >> 2;
    wire [14:0] fse_wt_sz    = out_pos - (tree_hdr_pos + 15'd1);
    wire [7:0]  direct_wt_sz = {1'b0, wt_size[7:1]} + {7'd0, wt_size[0]};

    logic [39:0] packed_lit_hdr;
    always_comb begin
        if (!use_4stream) begin
            packed_lit_hdr = {16'd0, comp_sz[9:0], lits_reg[9:0], 2'b00, 2'b10};
        end else if (lits_reg < 15'd1024) begin
            packed_lit_hdr = {16'd0, comp_sz[9:0], lits_reg[9:0], 2'b01, 2'b10};
        end else if (lits_reg < 15'd16384) begin
            packed_lit_hdr = {8'd0, comp_sz[13:0], lits_reg[13:0], 2'b10, 2'b10};
        end else begin
            packed_lit_hdr = {3'd0, comp_sz[14:0], 3'd0, lits_reg[14:0], 2'b11, 2'b10};
        end
    end

    // =========================================================================
    // Combinational BRAM Read Address Muxes
    // =========================================================================
    always_comb begin
        lit_rd_addr = 15'd0;
        r0_ra       = 8'd0;
        r1_ra       = 8'd0;
        r2_ra       = 9'd0;

        case (st)
            H_HIST_RD:        lit_rd_addr = scan_i;
            H_HIST_LD:        r0_ra       = lit_rd_data;
            H_PACK_RD:        r0_ra       = idx9[7:0];
            H_RDX_CNT_RD,
            H_RDX_SCT_RD: begin
                r0_ra = idx9[7:0];
                r1_ra = idx9[7:0];
            end
            H_TREE_RD: begin
                r1_ra = leaf_rd[7:0];
                r0_ra = node_rd[7:0];
            end
            H_DEP_INT_P:      r2_ra = 9'd256 + dep_idx;
            H_DEP_INT_D2:     r2_ra = 9'd256 + dep_parent;
            H_DEP_LEAF_P:     r2_ra = dep_idx;
            H_DEP_LEAF_D2:    r2_ra = 9'd256 + dep_parent;
            H_ASGN_RD:        r1_ra = idx9[7:0];
            H_CANON_RD:       r0_ra = idx9[7:0];
            H_FSE_TBL_RD:     r2_ra = {3'd0, idx9[5:0]};
            H_FSE_ENC_INIT_RD,
            H_FSE_ENC_RD:     r0_ra = fse_idx - 8'd1;
            H_FSE_ENC_INIT_R2: r2_ra = 9'd64 + {3'd0, fse_init_cstart};
            H_FSE_ENC_R2:     r2_ra = 9'd64 + {3'd0, fse_tidx_reg};
            H_WT_DIRECT_RD0:  r0_ra = idx9[7:0];
            H_WT_DIRECT_RD1:  r0_ra = idx9[7:0] + 8'd1;
            H_STRM_RD_LIT:    lit_rd_addr = strm_k;
            H_STRM_RD_CODE:   r0_ra       = lit_rd_data;
            default: ;
        endcase
    end

    // =========================================================================
    // Main Sequential FSM
    // =========================================================================
    integer k;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            st             <= H_IDLE;
            drain_ret      <= H_IDLE;
            done           <= 1'b0;
            ok             <= 1'b0;
            out_end        <= 15'd0;
            out_wr_en      <= 1'b0;
            out_wr_addr    <= 15'd0;
            out_wr_data    <= 8'd0;
            r0_we          <= 1'b0;
            r0_wa          <= 8'd0;
            r0_wd          <= 23'd0;
            r1_we          <= 1'b0;
            r1_wa          <= 8'd0;
            r1_wd          <= 23'd0;
            r2_we          <= 1'b0;
            r2_wa          <= 9'd0;
            r2_wd          <= 9'd0;
            lits_reg       <= 15'd0;
            base_reg       <= 15'd0;
            scan_i         <= 15'd0;
            cur_sym        <= 8'd0;
            idx9           <= 9'd0;
            n_sym          <= 9'd0;
            max_sym        <= 8'd0;
            rdx_pass       <= 2'd0;
            rdx_acc        <= 9'd0;
            rdx_b          <= 4'd0;
            leaf_rd        <= 9'd0;
            node_rd        <= 9'd0;
            node_wr        <= 9'd0;
            root_idx       <= 9'd0;
            child_sel      <= 1'b0;
            w_acc          <= 16'd0;
            dep_idx        <= 9'd0;
            dep_parent     <= 9'd0;
            dep_d_r        <= 4'd0;
            asgn_sym_r     <= 8'd0;
            asgn_freq_r    <= 15'd0;
            kraft_sum      <= 14'd0;
            kraft_def      <= 14'd0;
            k_pow2         <= 14'd1;
            max_nbits      <= 4'd1;
            cur_d          <= 4'd1;
            est_bits       <= 19'd0;
            w_sym          <= 4'd0;
            wnorm_sum      <= 8'd0;
            max_w_sym      <= 4'd0;
            max_w_val      <= 7'd0;
            div_rem        <= 16'd0;
            div_sub        <= 16'd0;
            div_quot       <= 7'd0;
            div_bit        <= 4'd0;
            wt_size        <= 8'd0;
            nc_rem         <= 7'd0;
            nc_thresh      <= 7'd0;
            nc_nbbits      <= 4'd0;
            nc_prev0       <= 1'b0;
            nc_sym         <= 4'd0;
            nc_zrun        <= 4'd0;
            nc_w_reg       <= 7'd0;
            nc_max_reg     <= 8'd0;
            fse_pos        <= 6'd0;
            fse_occ        <= 7'd0;
            fse_c1         <= 7'd0;
            fse_c2         <= 7'd0;
            fse_idx        <= 8'd0;
            fse_init_step  <= 2'd0;
            fse_which      <= 1'b0;
            fse_flush_step <= 2'd0;
            dir_hi_nib     <= 4'd0;
            fse_w_reg      <= 4'd0;
            fse_st_reg     <= 7'd0;
            fse_nb_reg     <= 3'd0;
            fse_maxnb_reg  <= 3'd0;
            fse_minst_reg  <= 8'd0;
            fse_dfs_reg    <= 8'sd0;
            fse_tidx_reg   <= 6'd0;
            fse_init_cstart<= 6'd0;
            fse_from_init  <= 1'b0;
            tt_maxnb_reg   <= 3'd0;
            out_pos        <= 15'd0;
            tree_hdr_pos   <= 15'd0;
            jt_pos         <= 15'd0;
            lit_hdr_len    <= 3'd3;
            use_4stream    <= 1'b0;
            strm_idx       <= 2'd0;
            strm_lo        <= 15'd0;
            strm_hi        <= 15'd0;
            strm_k         <= 15'd0;
            strm_start_out <= 15'd0;
            patch_step     <= 3'd0;
            bit_acc        <= 24'd0;
            bit_cnt        <= 5'd0;
            push_val       <= 16'd0;
            push_nb        <= 4'd0;
            draining       <= 1'b0;
            for (k = 0; k < 16; k = k + 1) begin
                rdx_cnt[k]      <= 9'd0;
                bl_count[k]     <= 9'd0;
                bl_rem[k]       <= 9'd0;
                val_per_rank[k] <= 11'd0;
            end
            for (k = 0; k < 12; k = k + 1) begin
                wcnt[k]       <= 9'd0;
                wnorm[k]      <= 7'd0;
                fse_cstart[k] <= 7'd0;
                fse_max_nb[k] <= 3'd0;
                fse_min_st[k] <= 8'd0;
                fse_d_fs[k]   <= 8'sd0;
            end
            for (k = 0; k < 13; k = k + 1) fse_cumul[k] <= 7'd0;
            for (k = 0; k < 4; k = k + 1) strm_len[k] <= 16'd0;
        end else begin
            // Default 1-cycle strobes low
            done      <= 1'b0;
            out_wr_en <= 1'b0;
            r0_we     <= 1'b0;
            r1_we     <= 1'b0;
            r2_we     <= 1'b0;

            // -----------------------------------------------------------------
            // Shared 1-byte/cycle LSB-first Bitstream Drainer (leaves bit_cnt < 8)
            // -----------------------------------------------------------------
            if (draining) begin
                if (bit_cnt >= 5'd8) begin
                    if (huf_overflow) begin
                        draining <= 1'b0;
                        st       <= H_DONE_FAIL;
                    end else begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_wr_data <= bit_acc[7:0];
                        out_pos     <= out_pos + 15'd1;
                        bit_acc     <= {8'd0, bit_acc[23:8]};
                        bit_cnt     <= bit_cnt - 5'd8;
                        if (bit_cnt < 5'd16) begin
                            draining <= 1'b0;
                            st       <= drain_ret;
                        end
                    end
                end else begin
                    draining <= 1'b0;
                    st       <= drain_ret;
                end
            end else begin
                case (st)
                    // ---------------------------------------------------------
                    // Shared Registered Bit-Pusher (bit_cnt always 0..7 here!)
                    // ---------------------------------------------------------
                    H_BIT_PUSH: begin
                        bit_acc <= bit_acc | ({8'd0, push_masked} << bit_cnt[2:0]);
                        bit_cnt <= bit_cnt + {1'b0, push_nb};
                        if (({2'd0, bit_cnt[2:0]} + {1'b0, push_nb}) >= 5'd8) begin
                            draining <= 1'b1;
                        end else begin
                            st <= drain_ret;
                        end
                    end

                    // ---------------------------------------------------------
                    // IDLE
                    // ---------------------------------------------------------
                    H_IDLE: begin
                        if (start) begin
                            lits_reg <= total_lits;
                            base_reg <= out_base;
                            if (total_lits < 15'd64) begin
                                st <= H_DONE_FAIL;
                            end else begin
                                idx9 <= 9'd0;
                                st   <= H_CLR_HIST;
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 1: Clear & Build 256-entry Literal Histogram in ram0
                    // ---------------------------------------------------------
                    H_CLR_HIST: begin
                        r0_we <= 1'b1;
                        r0_wa <= idx9[7:0];
                        r0_wd <= 23'd0;
                        if (idx9 == 9'd255) begin
                            scan_i <= 15'd0;
                            st     <= H_HIST_RD;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                        end
                    end

                    H_HIST_RD: begin
                        st <= H_HIST_LD;
                    end

                    H_HIST_LD: begin
                        cur_sym <= lit_rd_data;
                        st      <= H_HIST_WR;
                    end

                    H_HIST_WR: begin
                        r0_we <= 1'b1;
                        r0_wa <= cur_sym;
                        r0_wd <= {8'd0, r0_q[14:0] + 15'd1};
                        if (scan_i + 15'd1 >= lits_reg) begin
                            idx9    <= 9'd0;
                            n_sym   <= 9'd0;
                            max_sym <= 8'd0;
                            st      <= H_PACK_RD;
                        end else begin
                            scan_i <= scan_i + 15'd1;
                            st     <= H_HIST_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 1b: Pack active symbols {count[14:0], sym[7:0]} -> ram1
                    // ---------------------------------------------------------
                    H_PACK_RD: begin
                        st <= H_PACK_WR;
                    end

                    H_PACK_WR: begin
                        if (r0_q[14:0] != 15'd0) begin
                            r1_we   <= 1'b1;
                            r1_wa   <= n_sym[7:0];
                            r1_wd   <= {r0_q[14:0], idx9[7:0]};
                            n_sym   <= n_sym + 9'd1;
                            max_sym <= idx9[7:0];
                        end
                        if (idx9 == 9'd255) begin
                            rdx_pass <= 2'd0;
                            st       <= H_RDX_INIT;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_PACK_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 2: 4-Pass 4-Bit Radix Sort (ascending by count[14:0])
                    // ---------------------------------------------------------
                    H_RDX_INIT: begin
                        if (n_sym < 9'd2) begin
                            st <= H_DONE_FAIL;
                        end else begin
                            for (k = 0; k < 16; k = k + 1) rdx_cnt[k] <= 9'd0;
                            idx9 <= 9'd0;
                            st   <= H_RDX_CNT_RD;
                        end
                    end

                    H_RDX_CNT_RD: begin
                        st <= H_RDX_CNT_ACC;
                    end

                    H_RDX_CNT_ACC: begin
                        rdx_cnt[rdx_nib] <= rdx_cnt[rdx_nib] + 9'd1;
                        if (idx9 + 9'd1 >= n_sym) begin
                            rdx_b   <= 4'd0;
                            rdx_acc <= 9'd0;
                            st      <= H_RDX_PREFIX;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_RDX_CNT_RD;
                        end
                    end

                    H_RDX_PREFIX: begin
                        rdx_cnt[rdx_b] <= rdx_acc;
                        rdx_acc        <= rdx_acc + rdx_cnt[rdx_b];
                        if (rdx_b == 4'd15) begin
                            idx9 <= 9'd0;
                            st   <= H_RDX_SCT_RD;
                        end else begin
                            rdx_b <= rdx_b + 4'd1;
                        end
                    end

                    H_RDX_SCT_RD: begin
                        st <= H_RDX_SCT_WR;
                    end

                    H_RDX_SCT_WR: begin
                        if (rdx_pass[0]) begin
                            r1_we <= 1'b1;
                            r1_wa <= rdx_cnt[rdx_nib][7:0];
                            r1_wd <= rdx_src_q;
                        end else begin
                            r0_we <= 1'b1;
                            r0_wa <= rdx_cnt[rdx_nib][7:0];
                            r0_wd <= rdx_src_q;
                        end
                        rdx_cnt[rdx_nib] <= rdx_cnt[rdx_nib] + 9'd1;

                        if (idx9 + 9'd1 >= n_sym) begin
                            if (rdx_pass == 2'd3) begin
                                leaf_rd   <= 9'd0;
                                node_rd   <= 9'd0;
                                node_wr   <= 9'd0;
                                root_idx  <= n_sym - 9'd2;
                                child_sel <= 1'b0;
                                w_acc     <= 16'd0;
                                st        <= H_TREE_RD;
                            end else begin
                                rdx_pass <= rdx_pass + 2'd1;
                                st       <= H_RDX_INIT;
                            end
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_RDX_SCT_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 3: 2-Queue Optimal Huffman Tree Build
                    // ---------------------------------------------------------
                    H_TREE_RD: begin
                        st <= H_TREE_PICK;
                    end

                    H_TREE_PICK: begin
                        if ((leaf_rd < n_sym) && ((node_rd >= node_wr) || ({1'b0, r1_q[22:8]} <= r0_q[15:0]))) begin
                            r2_we   <= 1'b1;
                            r2_wa   <= {1'b0, leaf_rd[7:0]};
                            r2_wd   <= node_wr;
                            w_acc   <= child_sel ? (w_acc + {1'b0, r1_q[22:8]}) : {1'b0, r1_q[22:8]};
                            leaf_rd <= leaf_rd + 9'd1;
                        end else begin
                            r2_we   <= 1'b1;
                            r2_wa   <= {1'b1, node_rd[7:0]};
                            r2_wd   <= node_wr;
                            w_acc   <= child_sel ? (w_acc + r0_q[15:0]) : r0_q[15:0];
                            node_rd <= node_rd + 9'd1;
                        end

                        if (!child_sel) begin
                            child_sel <= 1'b1;
                            st        <= H_TREE_RD;
                        end else begin
                            child_sel <= 1'b0;
                            st        <= H_TREE_WR_NODE;
                        end
                    end

                    H_TREE_WR_NODE: begin
                        r0_we <= 1'b1;
                        r0_wa <= node_wr[7:0];
                        r0_wd <= {7'd0, w_acc};
                        if (node_wr == root_idx) begin
                            r2_we <= 1'b1;
                            r2_wa <= 9'd256 + root_idx;
                            r2_wd <= 9'd0;
                            for (k = 0; k < 16; k = k + 1) bl_count[k] <= 9'd0;
                            if (root_idx == 9'd0) begin
                                dep_idx <= 9'd0;
                                st      <= H_DEP_LEAF_P;
                            end else begin
                                dep_idx <= root_idx - 9'd1;
                                st      <= H_DEP_INT_P;
                            end
                        end else begin
                            node_wr <= node_wr + 9'd1;
                            st      <= H_TREE_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 3b: Compute Exact Node & Leaf Depths
                    // ---------------------------------------------------------
                    H_DEP_INT_P:  st <= H_DEP_INT_D;
                    H_DEP_INT_D:  begin dep_parent <= r2_q; st <= H_DEP_INT_D2; end
                    H_DEP_INT_D2: st <= H_DEP_INT_W;

                    H_DEP_INT_W: begin
                        r2_we <= 1'b1;
                        r2_wa <= 9'd256 + dep_idx;
                        r2_wd <= (r2_q >= 9'd15) ? 9'd15 : (r2_q + 9'd1);
                        if (dep_idx == 9'd0) begin
                            dep_idx <= 9'd0;
                            st      <= H_DEP_LEAF_P;
                        end else begin
                            dep_idx <= dep_idx - 9'd1;
                            st      <= H_DEP_INT_P;
                        end
                    end

                    H_DEP_LEAF_P:   st <= H_DEP_LEAF_D;
                    H_DEP_LEAF_D:   begin dep_parent <= r2_q; st <= H_DEP_LEAF_D2; end
                    H_DEP_LEAF_D2:  st <= H_DEP_LEAF_LAT;
                    H_DEP_LEAF_LAT: begin
                        dep_d_r <= (r2_q >= 9'd14) ? 4'd15 : (r2_q[3:0] + 4'd1);
                        st      <= H_DEP_LEAF_ACC;
                    end

                    H_DEP_LEAF_ACC: begin
                        bl_count[dep_d_r] <= bl_count[dep_d_r] + 9'd1;
                        if (dep_idx + 9'd1 >= n_sym) begin
                            st <= H_KRAFT_INIT;
                        end else begin
                            dep_idx <= dep_idx + 9'd1;
                            st      <= H_DEP_LEAF_P;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 4: Serial Kraft Sum (Horner) & Exact maxBits <= 11 Repair
                    // ---------------------------------------------------------
                    H_KRAFT_INIT: begin
                        bl_count[11] <= bl_count[11] + bl_count[12] + bl_count[13] + bl_count[14] + bl_count[15];
                        bl_count[12] <= 9'd0;
                        bl_count[13] <= 9'd0;
                        bl_count[14] <= 9'd0;
                        bl_count[15] <= 9'd0;
                        kraft_sum    <= 14'd0;
                        cur_d        <= 4'd1;
                        st           <= H_KRAFT_SUM;
                    end

                    H_KRAFT_SUM: begin
                        kraft_sum <= {kraft_sum[12:0], 1'b0} + {5'd0, bl_count[cur_d]};
                        if (cur_d == 4'd11) begin
                            st <= H_KRAFT_CHK;
                        end else begin
                            cur_d <= cur_d + 4'd1;
                        end
                    end

                    H_KRAFT_CHK: begin
                        if (kraft_sum == 14'd2048) begin
                            max_nbits <= 4'd1;
                            cur_d     <= 4'd1;
                            st        <= H_KRAFT_MAX;
                        end else if (kraft_sum > 14'd2048) begin
                            cur_d  <= 4'd10;
                            k_pow2 <= 14'd1; // 1 << (10 - 10) = 1
                            st     <= H_KRAFT_DEC_SCAN;
                        end else begin
                            kraft_def <= 14'd2048 - kraft_sum;
                            cur_d     <= 4'd11;
                            k_pow2    <= 14'd1; // 1 << (11 - 11) = 1
                            st        <= H_KRAFT_INC_SCAN;
                        end
                    end

                    H_KRAFT_DEC_SCAN: begin
                        if (bl_count[cur_d] > 9'd0) begin
                            st <= H_KRAFT_DEC_APPLY;
                        end else if (cur_d == 4'd1) begin
                            st <= H_DONE_FAIL;
                        end else begin
                            cur_d  <= cur_d - 4'd1;
                            k_pow2 <= {k_pow2[12:0], 1'b0};
                        end
                    end

                    H_KRAFT_DEC_APPLY: begin
                        bl_count[cur_d]        <= bl_count[cur_d] - 9'd1;
                        bl_count[cur_d + 4'd1] <= bl_count[cur_d + 4'd1] + 9'd1;
                        kraft_sum              <= kraft_sum - k_pow2;
                        st                     <= H_KRAFT_CHK;
                    end

                    H_KRAFT_INC_SCAN: begin
                        if (bl_count[cur_d] > 9'd0 && k_pow2 <= kraft_def) begin
                            st <= H_KRAFT_INC_APPLY;
                        end else if (cur_d == 4'd2) begin
                            st <= H_DONE_FAIL;
                        end else begin
                            cur_d  <= cur_d - 4'd1;
                            k_pow2 <= {k_pow2[12:0], 1'b0};
                        end
                    end

                    H_KRAFT_INC_APPLY: begin
                        bl_count[cur_d]        <= bl_count[cur_d] - 9'd1;
                        bl_count[cur_d - 4'd1] <= bl_count[cur_d - 4'd1] + 9'd1;
                        kraft_sum              <= kraft_sum + k_pow2;
                        st                     <= H_KRAFT_CHK;
                    end

                    H_KRAFT_MAX: begin
                        if (bl_count[cur_d] > 9'd0) max_nbits <= cur_d;
                        bl_rem[cur_d] <= bl_count[cur_d];
                        if (cur_d == 4'd11) begin
                            idx9     <= 9'd0;
                            est_bits <= 19'd0;
                            wt_size  <= 8'd0;
                            st       <= H_CLR_CODE;
                        end else begin
                            cur_d <= cur_d + 4'd1;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 5: Assign Weights & Canonical Codes into ram0[sym]
                    // ---------------------------------------------------------
                    H_CLR_CODE: begin
                        r0_we <= 1'b1;
                        r0_wa <= idx9[7:0];
                        r0_wd <= 23'd0;
                        if (idx9 == 9'd255) begin
                            cur_d <= max_nbits;
                            idx9  <= 9'd0;
                            st    <= H_ASGN_RD;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                        end
                    end

                    H_ASGN_RD: begin
                        if (bl_rem[cur_d] == 9'd0 && cur_d > 4'd1) begin
                            cur_d <= cur_d - 4'd1;
                        end else begin
                            st <= H_ASGN_LAT;
                        end
                    end

                    H_ASGN_LAT: begin
                        asgn_sym_r  <= r1_q[7:0];
                        asgn_freq_r <= r1_q[22:8];
                        st          <= H_ASGN_WR;
                    end

                    H_ASGN_WR: begin
                        r0_we         <= 1'b1;
                        r0_wa         <= asgn_sym_r;
                        r0_wd         <= {4'd0, cur_d, 11'd0, (max_nbits + 4'd1 - cur_d)};
                        bl_rem[cur_d] <= bl_rem[cur_d] - 9'd1;
                        est_bits      <= est_bits + ({4'd0, asgn_freq_r} * {15'd0, cur_d});

                        if (idx9 + 9'd1 >= n_sym) begin
                            st <= H_CANON_INIT;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_ASGN_RD;
                        end
                    end

                    H_CANON_INIT: begin
                        if ((est_bits[18:3] + 16'd16) >= {1'b0, lits_reg}) begin
                            st <= H_DONE_FAIL;
                        end else if (wt_size == 8'd0) begin
                            wt_size <= 8'd1;
                            cur_d   <= max_nbits;
                            rdx_acc <= 9'd0;
                            for (k = 0; k < 12; k = k + 1) wcnt[k] <= 9'd0;
                        end else begin
                            val_per_rank[cur_d] <= {2'd0, rdx_acc};
                            rdx_acc             <= (rdx_acc + bl_count[cur_d]) >> 1;
                            if (cur_d == 4'd1) begin
                                wt_size <= max_sym;
                                idx9    <= 9'd0;
                                st      <= H_CANON_RD;
                            end else begin
                                cur_d <= cur_d - 4'd1;
                            end
                        end
                    end

                    H_CANON_RD: st <= H_CANON_WR;

                    H_CANON_WR: begin
                        if (r0_q[18:15] != 4'd0) begin
                            r0_we <= 1'b1;
                            r0_wa <= idx9[7:0];
                            r0_wd <= {4'd0, r0_q[18:15], val_per_rank[r0_q[18:15]], r0_q[3:0]};
                            val_per_rank[r0_q[18:15]] <= val_per_rank[r0_q[18:15]] + 11'd1;
                        end
                        if (idx9[7:0] < max_sym) begin
                            wcnt[r0_q[3:0]] <= wcnt[r0_q[3:0]] + 9'd1;
                        end
                        if (idx9[7:0] == max_sym) begin
                            st <= H_WT_DECIDE;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_CANON_RD;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 6: Emit Huffman Tree Header (FSE-64 or Direct 4-bit)
                    // ---------------------------------------------------------
                    H_WT_DECIDE: begin
                        use_4stream  <= (lits_reg >= 15'd256);
                        lit_hdr_len  <= (lits_reg < 15'd1024) ? 3'd3 : (lits_reg < 15'd16384) ? 3'd4 : 3'd5;
                        tree_hdr_pos <= base_reg + ((lits_reg < 15'd1024) ? 15'd3 : (lits_reg < 15'd16384) ? 15'd4 : 15'd5);
                        out_pos      <= base_reg + ((lits_reg < 15'd1024) ? 15'd4 : (lits_reg < 15'd16384) ? 15'd5 : 15'd6);

                        if (wt_size >= 8'd3 &&
                            (({3'd0, wcnt[0] != 9'd0}  + {3'd0, wcnt[1] != 9'd0}
                            + {3'd0, wcnt[2] != 9'd0}  + {3'd0, wcnt[3] != 9'd0}
                            + {3'd0, wcnt[4] != 9'd0}  + {3'd0, wcnt[5] != 9'd0}
                            + {3'd0, wcnt[6] != 9'd0}  + {3'd0, wcnt[7] != 9'd0}
                            + {3'd0, wcnt[8] != 9'd0}  + {3'd0, wcnt[9] != 9'd0}
                            + {3'd0, wcnt[10] != 9'd0} + {3'd0, wcnt[11] != 9'd0}) >= 4'd2)) begin
                            w_sym     <= 4'd0;
                            wnorm_sum <= 8'd0;
                            st        <= H_WT_NORM_LOAD;
                        end else if (wt_size <= 8'd128) begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= base_reg + ((lits_reg < 15'd1024) ? 15'd3 : (lits_reg < 15'd16384) ? 15'd4 : 15'd5);
                            out_wr_data <= 8'd127 + wt_size;
                            idx9        <= 9'd0;
                            st          <= H_WT_DIRECT_RD0;
                        end else begin
                            st <= H_DONE_FAIL;
                        end
                    end

                    // Shift-subtract restoring divide (zero barrel shifters!)
                    H_WT_NORM_LOAD: begin
                        if (wcnt[w_sym] == 9'd0) begin
                            wnorm[w_sym] <= 7'd0;
                            if (w_sym == 4'd11) begin
                                w_sym     <= 4'd0;
                                max_w_sym <= 4'd0;
                                max_w_val <= 7'd0;
                                st        <= H_WT_NORM_FIND;
                            end else begin
                                w_sym <= w_sym + 4'd1;
                            end
                        end else begin
                            div_rem  <= ({1'b0, wcnt[w_sym], 6'd0} + {8'd0, wt_size >> 1});
                            div_sub  <= {2'd0, wt_size, 6'd0}; // wt_size << 6
                            div_quot <= 7'd0;
                            div_bit  <= 4'd7;
                            st       <= H_WT_NORM_STEP;
                        end
                    end

                    H_WT_NORM_STEP: begin
                        if (div_bit > 4'd0) begin
                            if (div_rem >= div_sub) begin
                                div_rem  <= div_rem - div_sub;
                                div_quot <= {div_quot[5:0], 1'b1};
                            end else begin
                                div_quot <= {div_quot[5:0], 1'b0};
                            end
                            div_sub <= {1'b0, div_sub[15:1]};
                            div_bit <= div_bit - 4'd1;
                        end else begin
                            wnorm[w_sym] <= (div_quot == 7'd0) ? 7'd1 : (div_quot > 7'd63 ? 7'd63 : div_quot);
                            wnorm_sum    <= wnorm_sum + {1'b0, (div_quot == 7'd0) ? 7'd1 : (div_quot > 7'd63 ? 7'd63 : div_quot)};
                            if (w_sym == 4'd11) begin
                                w_sym     <= 4'd0;
                                max_w_sym <= 4'd0;
                                max_w_val <= 7'd0;
                                st        <= H_WT_NORM_FIND;
                            end else begin
                                w_sym <= w_sym + 4'd1;
                                st    <= H_WT_NORM_LOAD;
                            end
                        end
                    end

                    // 12-cycle registered max-finder (eliminates -16.7ns ripple comparator!)
                    H_WT_NORM_FIND: begin
                        if (wnorm[w_sym] > max_w_val) begin
                            max_w_val <= wnorm[w_sym];
                            max_w_sym <= w_sym;
                        end
                        if (w_sym == 4'd11) begin
                            st <= H_WT_NORM_FIX;
                        end else begin
                            w_sym <= w_sym + 4'd1;
                        end
                    end

                    H_WT_NORM_FIX: begin
                        if (wnorm_sum == 8'd64) begin
                            st <= H_NC_INIT;
                        end else begin
                            if (wnorm_sum > 8'd64) begin
                                wnorm[max_w_sym] <= wnorm[max_w_sym] - 7'd1;
                                wnorm_sum        <= wnorm_sum - 8'd1;
                            end else begin
                                wnorm[max_w_sym] <= wnorm[max_w_sym] + 7'd1;
                                wnorm_sum        <= wnorm_sum + 8'd1;
                            end
                            w_sym     <= 4'd0;
                            max_w_sym <= 4'd0;
                            max_w_val <= 7'd0;
                            st        <= H_WT_NORM_FIND;
                        end
                    end

                    // Pipelined FSE_writeNCount header (tableLog=6 -> 4-bit header value 1)
                    H_NC_INIT: begin
                        bit_acc   <= 24'd1;
                        bit_cnt   <= 5'd4;
                        nc_rem    <= 7'd65;
                        nc_thresh <= 7'd64;
                        nc_nbbits <= 4'd7;
                        nc_prev0  <= 1'b0;
                        nc_sym    <= 4'd0;
                        nc_zrun   <= 4'd0;
                        st        <= H_NC_LOAD;
                    end

                    H_NC_ZERO_RUN: begin
                        if (nc_sym < 4'd12 && wnorm[nc_sym] == 7'd0) begin
                            nc_sym <= nc_sym + 4'd1;
                            if (nc_zrun == 4'd2) begin
                                push_val  <= 16'd3;
                                push_nb   <= 4'd2;
                                nc_zrun   <= 4'd0;
                                drain_ret <= H_NC_ZERO_RUN;
                                st        <= H_BIT_PUSH;
                            end else begin
                                nc_zrun <= nc_zrun + 4'd1;
                            end
                        end else begin
                            push_val  <= {12'd0, nc_zrun};
                            push_nb   <= 4'd2;
                            nc_zrun   <= 4'd0;
                            nc_prev0  <= 1'b0;
                            drain_ret <= H_NC_LOAD;
                            st        <= H_BIT_PUSH;
                        end
                    end

                    H_NC_LOAD: begin
                        if (nc_sym >= 4'd12 || nc_rem <= 7'd1) begin
                            st <= H_NC_FLUSH;
                        end else if (nc_prev0) begin
                            nc_zrun <= 4'd0;
                            st      <= H_NC_ZERO_RUN;
                        end else begin
                            nc_w_reg   <= wnorm[nc_sym];
                            nc_max_reg <= ({1'b0, nc_thresh} << 1) - 8'd1 - {1'b0, nc_rem};
                            st         <= H_NC_SYM;
                        end
                    end

                    H_NC_SYM: begin
                        push_val  <= {8'd0, nc_emit_val};
                        push_nb   <= nc_emit_bits;
                        nc_rem    <= nc_rem - nc_w_reg;
                        nc_prev0  <= (nc_w_reg == 7'd0);
                        nc_sym    <= nc_sym + 4'd1;
                        drain_ret <= H_NC_NORM;
                        st        <= H_BIT_PUSH;
                    end

                    H_NC_NORM: begin
                        if (nc_rem <= 7'd1) begin
                            nc_thresh <= 7'd1;  nc_nbbits <= 4'd1;
                        end else if (nc_rem >= 7'd64) begin
                            nc_thresh <= 7'd64; nc_nbbits <= 4'd7;
                        end else if (nc_rem >= 7'd32) begin
                            nc_thresh <= 7'd32; nc_nbbits <= 4'd6;
                        end else if (nc_rem >= 7'd16) begin
                            nc_thresh <= 7'd16; nc_nbbits <= 4'd5;
                        end else if (nc_rem >= 7'd8) begin
                            nc_thresh <= 7'd8;  nc_nbbits <= 4'd4;
                        end else if (nc_rem >= 7'd4) begin
                            nc_thresh <= 7'd4;  nc_nbbits <= 4'd3;
                        end else begin
                            nc_thresh <= 7'd2;  nc_nbbits <= 4'd2;
                        end
                        st <= H_NC_LOAD;
                    end

                    H_NC_FLUSH: begin
                        if (bit_cnt > 5'd0) begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= bit_acc[7:0];
                            out_pos     <= out_pos + 15'd1;
                            bit_acc     <= 24'd0;
                            bit_cnt     <= 5'd0;
                        end
                        st <= H_FSE_SPREAD_INIT;
                    end

                    // Build 64-state FSE CTable inside ram2[0..127] (0 extra FFs!)
                    H_FSE_SPREAD_INIT: begin
                        fse_cumul[0] <= 7'd0;
                        w_sym        <= 4'd0;
                        fse_pos      <= 6'd0;
                        fse_occ      <= 7'd0;
                        st           <= H_FSE_SPREAD;
                    end

                    H_FSE_SPREAD: begin
                        if (w_sym >= 4'd12) begin
                            idx9 <= 9'd0;
                            st   <= H_FSE_TBL_RD;
                        end else if (fse_occ == 7'd0) begin
                            fse_cstart[w_sym]       <= fse_cumul[w_sym];
                            fse_cumul[w_sym + 4'd1] <= fse_cumul[w_sym] + wnorm[w_sym];
                            if (wnorm[w_sym] == 7'd0) begin
                                w_sym <= w_sym + 4'd1;
                            end else begin
                                r2_we   <= 1'b1;
                                r2_wa   <= {3'd0, fse_pos};
                                r2_wd   <= {5'd0, w_sym};
                                fse_pos <= fse_pos + 6'd43;
                                if (wnorm[w_sym] == 7'd1) begin
                                    w_sym <= w_sym + 4'd1;
                                end else begin
                                    fse_occ <= 7'd1;
                                end
                            end
                        end else begin
                            r2_we   <= 1'b1;
                            r2_wa   <= {3'd0, fse_pos};
                            r2_wd   <= {5'd0, w_sym};
                            fse_pos <= fse_pos + 6'd43;
                            if (fse_occ + 7'd1 >= wnorm[w_sym]) begin
                                fse_occ <= 7'd0;
                                w_sym   <= w_sym + 4'd1;
                            end else begin
                                fse_occ <= fse_occ + 7'd1;
                            end
                        end
                    end

                    H_FSE_TBL_RD: st <= H_FSE_TBL_WR;

                    H_FSE_TBL_WR: begin
                        // r2_q[3:0] = fse_tbl_sym[idx9]
                        r2_we <= 1'b1;
                        r2_wa <= 9'd64 + {3'd0, fse_cumul[r2_q[3:0]][5:0]};
                        r2_wd <= 9'd64 + {3'd0, idx9[5:0]};
                        fse_cumul[r2_q[3:0]] <= fse_cumul[r2_q[3:0]] + 7'd1;
                        if (idx9 == 9'd63) begin
                            w_sym <= 4'd0;
                            st    <= H_FSE_TT_BUILD;
                        end else begin
                            idx9 <= idx9 + 9'd1;
                            st   <= H_FSE_TBL_RD;
                        end
                    end

                    H_FSE_TT_BUILD: begin
                        if (wnorm[w_sym] == 7'd1) begin
                            fse_max_nb[w_sym] <= 3'd6;
                            fse_min_st[w_sym] <= 8'd64;
                            fse_d_fs[w_sym]   <= $signed({1'b0, fse_cstart[w_sym]}) - 8'sd1;
                            if (w_sym == 4'd11) begin
                                fse_idx       <= wt_size;
                                fse_init_step <= 2'd0;
                                bit_acc       <= 24'd0;
                                bit_cnt       <= 5'd0;
                                st            <= H_FSE_ENC_INIT_RD;
                            end else begin
                                w_sym <= w_sym + 4'd1;
                            end
                        end else if (wnorm[w_sym] > 7'd1) begin
                            tt_maxnb_reg      <= 3'd6 - highbit6(wnorm[w_sym][5:0] - 6'd1);
                            fse_max_nb[w_sym] <= 3'd6 - highbit6(wnorm[w_sym][5:0] - 6'd1);
                            fse_d_fs[w_sym]   <= $signed({1'b0, fse_cstart[w_sym]}) - $signed({1'b0, wnorm[w_sym]});
                            st                <= H_FSE_TT_BUILD2;
                        end else begin
                            if (w_sym == 4'd11) begin
                                fse_idx       <= wt_size;
                                fse_init_step <= 2'd0;
                                bit_acc       <= 24'd0;
                                bit_cnt       <= 5'd0;
                                st            <= H_FSE_ENC_INIT_RD;
                            end else begin
                                w_sym <= w_sym + 4'd1;
                            end
                        end
                    end

                    H_FSE_TT_BUILD2: begin
                        fse_min_st[w_sym] <= {1'b0, wnorm[w_sym]} << tt_maxnb_reg;
                        if (w_sym == 4'd11) begin
                            fse_idx       <= wt_size;
                            fse_init_step <= 2'd0;
                            bit_acc       <= 24'd0;
                            bit_cnt       <= 5'd0;
                            st            <= H_FSE_ENC_INIT_RD;
                        end else begin
                            w_sym <= w_sym + 4'd1;
                            st    <= H_FSE_TT_BUILD;
                        end
                    end

                    // Pipelined 2-state interleaved reverse FSE encoding of wt[0..wt_size-1]
                    H_FSE_ENC_INIT_RD: st <= H_FSE_ENC_INIT_LD;

                    H_FSE_ENC_INIT_LD: begin
                        fse_w_reg <= r0_q[3:0];
                        if (wt_size[0] && fse_init_step == 2'd2) begin
                            // Odd length step 2: encode C1 with wt[wt_size-3] using main pipeline!
                            fse_st_reg    <= fse_c1;
                            fse_which     <= 1'b1;
                            fse_from_init <= 1'b1;
                            st            <= H_FSE_ENC_CALC1;
                        end else begin
                            fse_init_cstart <= fse_cstart[r0_q[3:0]][5:0];
                            st              <= H_FSE_ENC_INIT_R2;
                        end
                    end

                    H_FSE_ENC_INIT_R2: st <= H_FSE_ENC_INIT;

                    H_FSE_ENC_INIT: begin
                        fse_idx <= fse_idx - 8'd1;
                        if (wt_size[0]) begin
                            if (fse_init_step == 2'd0) begin
                                fse_c1        <= r2_q[6:0];
                                fse_init_step <= 2'd1;
                                st            <= H_FSE_ENC_INIT_RD;
                            end else begin
                                fse_c2        <= r2_q[6:0];
                                fse_init_step <= 2'd2;
                                st            <= H_FSE_ENC_INIT_RD;
                            end
                        end else begin
                            if (fse_init_step == 2'd0) begin
                                fse_c2        <= r2_q[6:0];
                                fse_init_step <= 2'd1;
                                st            <= H_FSE_ENC_INIT_RD;
                            end else begin
                                fse_c1         <= r2_q[6:0];
                                fse_which      <= 1'b0;
                                fse_from_init  <= 1'b0;
                                fse_flush_step <= 2'd0;
                                st             <= (fse_idx == 8'd1) ? H_FSE_ENC_FLUSH : H_FSE_ENC_RD;
                            end
                        end
                    end

                    H_FSE_ENC_RD: st <= H_FSE_ENC_LD;

                    H_FSE_ENC_LD: begin
                        fse_w_reg     <= r0_q[3:0];
                        fse_st_reg    <= fse_which ? fse_c1 : fse_c2;
                        fse_from_init <= 1'b0;
                        st            <= H_FSE_ENC_CALC1;
                    end

                    H_FSE_ENC_CALC1: begin
                        fse_maxnb_reg <= fse_max_nb[fse_w_reg];
                        fse_minst_reg <= fse_min_st[fse_w_reg];
                        fse_dfs_reg   <= fse_d_fs[fse_w_reg];
                        st            <= H_FSE_ENC_CALC2;
                    end

                    H_FSE_ENC_CALC2: begin
                        fse_nb_reg <= ({1'b0, fse_st_reg} >= fse_minst_reg)
                                      ? fse_maxnb_reg : (fse_maxnb_reg - 3'd1);
                        st         <= H_FSE_ENC_CALC3;
                    end

                    H_FSE_ENC_CALC3: begin
                        fse_tidx_reg <= fse_tidx_s[5:0];
                        st           <= H_FSE_ENC_R2;
                    end

                    H_FSE_ENC_R2: begin
                        st <= H_FSE_ENC_STEP;
                    end

                    H_FSE_ENC_STEP: begin
                        if (fse_which) fse_c1 <= r2_q[6:0];
                        else           fse_c2 <= r2_q[6:0];
                        fse_which      <= fse_from_init ? 1'b0 : ~fse_which;
                        fse_from_init  <= 1'b0;
                        fse_idx        <= fse_idx - 8'd1;
                        fse_flush_step <= 2'd0;
                        push_val       <= {9'd0, fse_st_reg};
                        push_nb        <= {1'b0, fse_nb_reg};
                        drain_ret      <= (fse_idx == 8'd1) ? H_FSE_ENC_FLUSH : H_FSE_ENC_RD;
                        st             <= H_BIT_PUSH;
                    end

                    // Flush C2 (6b), C1 (6b), sentinel 1 (1b), remaining byte
                    H_FSE_ENC_FLUSH: begin
                        if (fse_flush_step == 2'd0) begin
                            push_val       <= {10'd0, fse_c2[5:0]};
                            push_nb        <= 4'd6;
                            fse_flush_step <= 2'd1;
                            drain_ret      <= H_FSE_ENC_FLUSH;
                            st             <= H_BIT_PUSH;
                        end else if (fse_flush_step == 2'd1) begin
                            push_val       <= {10'd0, fse_c1[5:0]};
                            push_nb        <= 4'd6;
                            fse_flush_step <= 2'd2;
                            drain_ret      <= H_FSE_ENC_FLUSH;
                            st             <= H_BIT_PUSH;
                        end else if (fse_flush_step == 2'd2) begin
                            push_val       <= 16'd1;
                            push_nb        <= 4'd1;
                            fse_flush_step <= 2'd3;
                            drain_ret      <= H_FSE_ENC_FLUSH;
                            st             <= H_BIT_PUSH;
                        end else begin
                            if (bit_cnt > 5'd0) begin
                                out_wr_en   <= 1'b1;
                                out_wr_addr <= out_pos;
                                out_wr_data <= bit_acc[7:0];
                                out_pos     <= out_pos + 15'd1;
                                bit_acc     <= 24'd0;
                                bit_cnt     <= 5'd0;
                            end
                            st <= H_FSE_ENC_FINISH;
                        end
                    end

                    H_FSE_ENC_FINISH: begin
                        if (fse_wt_sz < 15'd128 && (wt_size > 8'd128 || fse_wt_sz < {7'd0, direct_wt_sz})) begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= tree_hdr_pos;
                            out_wr_data <= fse_wt_sz[7:0];
                            st          <= H_STRM_INIT;
                        end else if (wt_size <= 8'd128) begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= tree_hdr_pos;
                            out_wr_data <= 8'd127 + wt_size;
                            out_pos     <= tree_hdr_pos + 15'd1;
                            idx9        <= 9'd0;
                            st          <= H_WT_DIRECT_RD0;
                        end else begin
                            st <= H_DONE_FAIL;
                        end
                    end

                    // Direct 4-bit weights emitter (for wt_size <= 128)
                    H_WT_DIRECT_RD0: st <= H_WT_DIRECT_RD1;

                    H_WT_DIRECT_RD1: begin
                        dir_hi_nib <= r0_q[3:0];
                        st         <= H_WT_DIRECT_WR;
                    end

                    H_WT_DIRECT_WR: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= out_pos;
                        out_wr_data <= {dir_hi_nib, ((idx9[7:0] + 8'd1 < wt_size) ? r0_q[3:0] : 4'd0)};
                        out_pos     <= out_pos + 15'd1;
                        if (idx9[7:0] + 8'd2 >= wt_size) begin
                            st <= H_STRM_INIT;
                        end else begin
                            idx9 <= idx9 + 9'd2;
                            st   <= H_WT_DIRECT_RD0;
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 7: Emit 4-Stream (or 1-Stream) Huffman Bitstreams
                    // ---------------------------------------------------------
                    H_STRM_INIT: begin
                        strm_idx <= 2'd0;
                        bit_acc  <= 24'd0;
                        bit_cnt  <= 5'd0;
                        if (use_4stream) begin
                            jt_pos         <= out_pos;
                            out_pos        <= out_pos + 15'd6;
                            strm_start_out <= out_pos + 15'd6;
                            strm_lo        <= 15'd0;
                            strm_hi        <= seg_size;
                            strm_k         <= seg_size - 15'd1;
                        end else begin
                            strm_start_out <= out_pos;
                            strm_lo        <= 15'd0;
                            strm_hi        <= lits_reg;
                            strm_k         <= lits_reg - 15'd1;
                        end
                        st <= H_STRM_RD_LIT;
                    end

                    H_STRM_RD_LIT:  st <= H_STRM_RD_CODE;
                    H_STRM_RD_CODE: st <= H_STRM_PUSH;

                    H_STRM_PUSH: begin
                        // Stage r0_q directly into registered push_val / push_nb!
                        push_val <= {5'd0, r0_q[14:4]};
                        push_nb  <= r0_q[18:15];
                        if (strm_k == strm_lo) begin
                            drain_ret <= H_STRM_CLOSE;
                        end else begin
                            strm_k    <= strm_k - 15'd1;
                            drain_ret <= H_STRM_RD_LIT;
                        end
                        st <= H_BIT_PUSH;
                    end

                    H_STRM_CLOSE: begin
                        push_val  <= 16'd1;
                        push_nb   <= 4'd1;
                        drain_ret <= H_STRM_DRAIN;
                        st        <= H_BIT_PUSH;
                    end

                    H_STRM_DRAIN: begin
                        if (bit_cnt > 5'd0) begin
                            if (huf_overflow) begin
                                st <= H_DONE_FAIL;
                            end else begin
                                out_wr_en   <= 1'b1;
                                out_wr_addr <= out_pos;
                                out_wr_data <= bit_acc[7:0];
                                out_pos     <= out_pos + 15'd1;
                                bit_acc     <= 24'd0;
                                bit_cnt     <= 5'd0;
                            end
                        end else begin
                            strm_len[strm_idx] <= {1'b0, out_pos - strm_start_out};
                            if (use_4stream && strm_idx < 2'd3) begin
                                strm_idx       <= strm_idx + 2'd1;
                                strm_start_out <= out_pos;
                                strm_lo        <= strm_hi;
                                if (strm_idx == 2'd2) begin
                                    strm_hi <= lits_reg;
                                    strm_k  <= lits_reg - 15'd1;
                                end else begin
                                    strm_hi <= strm_hi + seg_size;
                                    strm_k  <= strm_hi + seg_size - 15'd1;
                                end
                                bit_acc <= 24'd0;
                                bit_cnt <= 5'd0;
                                st      <= H_STRM_RD_LIT;
                            end else begin
                                if (huf_overflow) begin
                                    st <= H_DONE_FAIL;
                                end else begin
                                    patch_step <= 3'd0;
                                    st         <= use_4stream ? H_PATCH_JT : H_PATCH_HDR;
                                end
                            end
                        end
                    end

                    // ---------------------------------------------------------
                    // Phase 8: Backpatch Jump Table & Literals Section Header
                    // ---------------------------------------------------------
                    H_PATCH_JT: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= jt_pos + {12'd0, patch_step};
                        case (patch_step)
                            3'd0: out_wr_data <= strm_len[0][7:0];
                            3'd1: out_wr_data <= strm_len[0][15:8];
                            3'd2: out_wr_data <= strm_len[1][7:0];
                            3'd3: out_wr_data <= strm_len[1][15:8];
                            3'd4: out_wr_data <= strm_len[2][7:0];
                            default: out_wr_data <= strm_len[2][15:8];
                        endcase
                        if (patch_step == 3'd5) begin
                            patch_step <= 3'd0;
                            st         <= H_PATCH_HDR;
                        end else begin
                            patch_step <= patch_step + 3'd1;
                        end
                    end

                    H_PATCH_HDR: begin
                        out_wr_en   <= 1'b1;
                        out_wr_addr <= base_reg + {12'd0, patch_step};
                        case (patch_step)
                            3'd0: out_wr_data <= packed_lit_hdr[7:0];
                            3'd1: out_wr_data <= packed_lit_hdr[15:8];
                            3'd2: out_wr_data <= packed_lit_hdr[23:16];
                            3'd3: out_wr_data <= packed_lit_hdr[31:24];
                            default: out_wr_data <= packed_lit_hdr[39:32];
                        endcase
                        if (patch_step + 3'd1 >= lit_hdr_len) begin
                            st <= H_DONE_OK;
                        end else begin
                            patch_step <= patch_step + 3'd1;
                        end
                    end

                    H_DONE_OK: begin
                        ok      <= 1'b1;
                        out_end <= out_pos;
                        done    <= 1'b1;
                        st      <= H_IDLE;
                    end

                    H_DONE_FAIL: begin
                        ok      <= 1'b0;
                        out_end <= base_reg;
                        done    <= 1'b1;
                        st      <= H_IDLE;
                    end

                    default: st <= H_IDLE;
                endcase
            end
        end
    end

endmodule
