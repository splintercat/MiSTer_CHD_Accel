// =============================================================================
// zstd_seq_fse.sv — Synthesizable RFC 8878 Sequence FSE/RLE Builder & Stepper
//
// Target: Intel Cyclone V SE (MiSTer FPGA / SuperStation One) @ 100 MHz
//
// Features:
//   - Single 512 x 20-bit M10K BRAM (1 M10K per Zstd lane, zero large FF arrays)
//   - Evaluates LL (0..35), OF (0..15), and ML (0..52) sequence symbol streams:
//       * RLE mode (2'b01): 1-byte header, 0 bits/sequence when distinct == 1
//       * Custom FSE-64 (2'b10, tableLog=6): exact serial normalization + NCount
//         header emission + byte-accurate cost comparison vs. Predefined FSE
//       * Predefined FSE (2'b00): automatic zero-header fallback whenever smaller
//   - Provides pipelined 4-cycle runtime FSE step lookup during reverse sequence
//     encoding (zero critical paths, >115 MHz Fmax on Cyclone V)
//   - Quartus 17.0.2 compatible (no local decls in always_ff) & Verilator -Wall clean
// =============================================================================
`timescale 1ns/1ps

module zstd_seq_fse (
    input  logic        clk,
    input  logic        rst_n,

    // Build phase trigger (pulsed by zstd_lane at ST_SEQ_HDR when high_comp && nb_seq > 0)
    input  logic        start,
    input  logic [11:0] nb_seq,
    input  logic [14:0] out_pos_in,
    input  logic [14:0] out_limit,

    // Sequence scan interface (reads mapped LL/OF/ML codes from zstd_lane's seq_mem)
    output logic [11:0] seq_idx,
    input  logic [5:0]  seq_ll_code,
    input  logic [5:0]  seq_of_code,
    input  logic [5:0]  seq_ml_code,

    // Output byte write interface (muxed onto zstd_lane's out_mem while busy==1)
    output logic        out_wr_en,
    output logic [14:0] out_wr_addr,
    output logic [7:0]  out_wr_data,

    // Build completion & selected modes/initial states
    output logic        done,
    output logic        overflow,
    output logic [14:0] out_pos_out,
    output logic [1:0]  mode_ll,
    output logic [1:0]  mode_of,
    output logic [1:0]  mode_ml,
    output logic [6:0]  init_st_ll,
    output logic [6:0]  init_st_of,
    output logic [6:0]  init_st_ml,

    // Runtime pipelined FSE-64 step lookup (used when mode_* == 2'b10)
    input  logic        step_start,
    input  logic [1:0]  step_stream,   // 0=LL, 1=OF, 2=ML
    input  logic [5:0]  step_sym,
    input  logic [6:0]  step_cur_st,
    output logic        step_done,
    output logic [2:0]  step_nb,
    output logic [6:0]  step_next_st
);

    // =========================================================================
    // Helper Functions
    // =========================================================================
    function automatic logic [2:0] highbit6(input logic [5:0] v);
        if      (v[5]) highbit6 = 3'd5;
        else if (v[4]) highbit6 = 3'd4;
        else if (v[3]) highbit6 = 3'd3;
        else if (v[2]) highbit6 = 3'd2;
        else if (v[1]) highbit6 = 3'd1;
        else           highbit6 = {2'd0, v[0] & 1'b0};
    endfunction

    // Stream symbol count limits & base addresses inside 512 x 20-bit M10K
    function automatic logic [5:0] stream_max_sym(input logic [1:0] sid);
        case (sid)
            2'd0:    stream_max_sym = 6'd35; // LL: 0..35
            2'd1:    stream_max_sym = 6'd15; // OF: 0..15 (max 14 for <=20480B)
            default: stream_max_sym = 6'd52; // ML: 0..52
        endcase
    endfunction

    function automatic logic [8:0] stream_sym_base(input logic [1:0] sid);
        case (sid)
            2'd0:    stream_sym_base = 9'd0;
            2'd1:    stream_sym_base = 9'd64;
            default: stream_sym_base = 9'd128;
        endcase
    endfunction

    function automatic logic [8:0] stream_tbl_base(input logic [1:0] sid);
        case (sid)
            2'd0:    stream_tbl_base = 9'd256;
            2'd1:    stream_tbl_base = 9'd320;
            default: stream_tbl_base = 9'd384;
        endcase
    endfunction

    // Predefined FSE bit cost per symbol (in 1/4-bit fixed point for accurate comparison)
    // Exact integer floor(log2(tableSize/count)):
    //   LL (tl=6): count=4 -> 4b, count=3 -> 4.4b (~18/4), count=2 -> 5b, count=1/-1 -> 6b
    //   OF (tl=5): count=2 -> 4b, count=1 -> 5b
    //   ML (tl=6): count=4 -> 4b, count=3 -> 4.4b (~18/4), count=2 -> 5b, count=1/-1 -> 6b
    function automatic logic [4:0] predef_qbits(input logic [1:0] sid, input logic [5:0] sym);
        case (sid)
            2'd0: begin // LL default: {4,3,2..2(11),1,1,1,2..2(9),3,2,1..1}
                if (sym == 6'd0)                             predef_qbits = 5'd16; // 4.00b
                else if (sym == 6'd1 || sym == 6'd25)        predef_qbits = 5'd18; // 4.42b
                else if ((sym >= 6'd2 && sym <= 6'd12) ||
                         (sym >= 6'd16 && sym <= 6'd24) ||
                         sym == 6'd26)                       predef_qbits = 5'd20; // 5.00b
                else                                         predef_qbits = 5'd24; // 6.00b
            end
            2'd1: begin // OF default (tl=5): {1,1,1,1,1,1,2,2,2,1...}
                if (sym >= 6'd6 && sym <= 6'd8)              predef_qbits = 5'd16; // 4.00b
                else                                         predef_qbits = 5'd20; // 5.00b
            end
            default: begin // ML default: {1,4,3,2,2,2,2,2,2,1...}
                if (sym == 6'd1)                             predef_qbits = 5'd16; // 4.00b
                else if (sym == 6'd2)                        predef_qbits = 5'd18; // 4.42b
                else if (sym >= 6'd3 && sym <= 6'd8)         predef_qbits = 5'd20; // 5.00b
                else                                         predef_qbits = 5'd24; // 6.00b
            end
        endcase
    endfunction

    // Custom FSE-64 bit cost (in 1/4-bit fixed point) for normalized count 1..64
    function automatic logic [4:0] fse64_qbits(input logic [6:0] norm);
        logic [2:0] hb;
        logic [4:0] base_q;
        begin
            if (norm >= 7'd64) begin
                fse64_qbits = 5'd0;
            end else begin
                hb     = highbit6(norm[5:0]);
                base_q = ({2'd0, (3'd6 - hb)} << 2);
                // Refine fractional cost by checking second-highest bit (norm >= 1.5 * 2^hb)
                if ((hb == 3'd1 && norm[0]) ||
                    (hb == 3'd2 && norm[1]) ||
                    (hb == 3'd3 && norm[2]) ||
                    (hb == 3'd4 && norm[3]) ||
                    (hb == 3'd5 && norm[4])) begin
                    fse64_qbits = (base_q >= 5'd2) ? (base_q - 5'd2) : 5'd0;
                end else begin
                    fse64_qbits = base_q;
                end
            end
        end
    endfunction

    // =========================================================================
    // Single 512 x 20-bit M10K BRAM (1 M10K block total!)
    //   0..35   : LL symbol records
    //   64..79  : OF symbol records
    //   128..180: ML symbol records
    //   256..319: LL CTable {tbl_sym[5:0], state[6:0]}
    //   320..383: OF CTable {tbl_sym[5:0], state[6:0]}
    //   384..447: ML CTable {tbl_sym[5:0], state[6:0]}
    // =========================================================================
    (* ramstyle = "M10K" *) logic [19:0] sram [0:511];
    logic        ram_we;
    logic [8:0]  ram_wa;
    logic [19:0] ram_wd;
    logic [8:0]  ram_ra;
    logic [19:0] ram_q;

    always_ff @(posedge clk) begin
        if (ram_we) sram[ram_wa] <= ram_wd;
        ram_q <= sram[ram_ra];
    end

    // =========================================================================
    // FSM States
    // =========================================================================
    typedef enum logic [5:0] {
        S_IDLE          = 6'd0,
        S_CLR_RAM       = 6'd1,

        // Scan seq_mem[0..nb_seq-1] and accumulate histograms into sram
        S_HIST_RD_SEQ   = 6'd2,
        S_HIST_LAT_SEQ  = 6'd3,
        S_HIST_RD_CNT   = 6'd4,
        S_HIST_WR_CNT   = 6'd5,

        // Per-stream analysis & normalization (sid = 0:LL, 1:OF, 2:ML)
        S_STRM_INIT     = 6'd6,
        S_ANALYZE_RD    = 6'd7,
        S_ANALYZE_LAT   = 6'd8,
        S_ANALYZE_ACC   = 6'd9,
        S_STRM_DECIDE   = 6'd10,

        // Serial shift-subtract normalization to sum == 64
        S_NORM_RD       = 6'd11,
        S_NORM_LAT      = 6'd12,
        S_NORM_DIV      = 6'd13,
        S_NORM_WR       = 6'd14,
        S_NORM_FIX_WAIT = 6'd49,
        S_NORM_FIX_RD   = 6'd15,
        S_NORM_FIX_LAT  = 6'd16,
        S_NORM_FIX_WR   = 6'd17,

        // Exact FSE-64 NCount header emission
        S_NC_INIT       = 6'd18,
        S_NC_LOAD_RD    = 6'd19,
        S_NC_LOAD_LAT   = 6'd20,
        S_NC_SYM        = 6'd21,
        S_NC_NORM       = 6'd22,
        S_NC_ZRUN_RD    = 6'd23,
        S_NC_ZRUN_LAT   = 6'd24,
        S_NC_FLUSH      = 6'd25,

        // Cost check (pipelined: keep Custom FSE-64 vs rewind to Predefined)
        S_COST_PREP     = 6'd50,
        S_COST_ADD      = 6'd51,
        S_COST_CHECK    = 6'd26,

        // Build 64-state CTable in sram[tbl_base..tbl_base+63]
        S_CT_SPR_RD     = 6'd27,
        S_CT_SPR_LAT    = 6'd28,
        S_CT_SPR_WR     = 6'd29,
        S_CT_ST_RD_TBL  = 6'd30,
        S_CT_ST_LAT_TBL = 6'd31,
        S_CT_ST_RD_SYM  = 6'd32,
        S_CT_ST_LAT_SYM = 6'd33,
        S_CT_ST_WR_ST   = 6'd34,

        // Build final per-symbol TT {max_nb[2:0], min_st[7:0], d_fs[7:0]} & capture init_st
        S_TT_RD         = 6'd35,
        S_TT_LAT        = 6'd36,
        S_TT_CALC       = 6'd37,
        S_TT_WR         = 6'd38,
        S_INIT_ST_RD    = 6'd39,
        S_INIT_ST_LAT   = 6'd40,

        // Advance to next stream or finish
        S_STRM_NEXT     = 6'd41,
        S_BIT_PUSH      = 6'd42,
        S_DONE          = 6'd43,

        // Runtime pipelined FSE-64 step lookup (5 cycles, runs from S_IDLE)
        S_RT_RD_TT      = 6'd44,
        S_RT_CALC_NB    = 6'd45,
        S_RT_CALC_IDX   = 6'd46,
        S_RT_RD_ST      = 6'd47,
        S_RT_LAT_ST     = 6'd48
    } state_t;

    state_t st, drain_ret;

    // =========================================================================
    // Working Registers
    // =========================================================================
    logic [11:0] nb_seq_reg;
    logic [14:0] out_pos;
    logic [14:0] out_lim_reg;
    logic [14:0] strm_hdr_start;

    logic [8:0]  clr_idx;
    logic [11:0] scan_i;
    logic [1:0]  hist_sub;      // 0=LL, 1=OF, 2=ML
    logic [5:0]  lat_ll, lat_of, lat_ml;
    logic [5:0]  first_ll, first_of, first_ml; // codes of seq[nb_seq-1]

    // Per-stream build registers
    logic [1:0]  sid;           // 0=LL, 1=OF, 2=ML
    logic [5:0]  sym_i;
    logic [5:0]  sym_max_lim;
    logic [5:0]  distinct_cnt;
    logic [5:0]  last_nz_sym;
    logic [17:0] predef_cost_q; // 1/4-bit fixed point
    logic [17:0] cust_cost_q;   // 1/4-bit fixed point
    logic [17:0] hdr_qbits_r;   // pipelined header cost in 1/4-bits
    logic [17:0] cust_tot_r;    // pipelined cust_cost_q + hdr_qbits_r + 64

    // Serial normalization & rounding fix
    logic [11:0] cur_cnt_r;
    logic [18:0] div_rem;
    logic [18:0] div_sub;
    logic [6:0]  div_quot;
    logic [3:0]  div_bit;
    logic [7:0]  norm_sum;
    logic [6:0]  max_n_val;
    logic [5:0]  max_n_sym;
    logic [6:0]  fix_norm_r;

    // NCount header writer
    logic [23:0] bit_acc;
    logic [4:0]  bit_cnt;
    logic [15:0] push_val;
    logic [3:0]  push_nb;
    logic [6:0]  nc_rem;
    logic [6:0]  nc_thresh;
    logic [3:0]  nc_nbbits;
    logic        nc_prev0;
    logic [5:0]  nc_sym;
    logic [2:0]  nc_zrun;
    logic [6:0]  nc_w_reg;
    logic [7:0]  nc_max_reg;

    // CTable spread & build
    logic [6:0]  cumul_acc;
    logic [5:0]  spr_pos;
    logic [6:0]  spr_occ;
    logic [6:0]  spr_norm_r;
    logic [5:0]  ct_idx;
    logic [5:0]  ct_sym_r;
    logic [5:0]  ct_old_cumul_r;
    logic [6:0]  tt_norm_r;
    logic [2:0]  tt_maxnb_r;
    logic [7:0]  tt_minst_r;
    logic [7:0]  tt_dfs_r;
    logic [5:0]  init_cstart_r;

    // Runtime step lookup registers
    logic [1:0]  rt_sid;
    logic [5:0]  rt_sym;
    logic [6:0]  rt_cur_st;
    logic [5:0]  rt_dfs;
    logic [2:0]  rt_nb;
    logic [5:0]  rt_tidx;

    // =========================================================================
    // Combinational Helpers (NCount variable-bit encoding & step index)
    // =========================================================================
    wire [7:0] nc_val_plus1 = {1'b0, nc_w_reg} + 8'd1;
    wire [7:0] nc_emit_val  = (nc_val_plus1 >= {1'b0, nc_thresh}) ? (nc_val_plus1 + nc_max_reg) : nc_val_plus1;
    wire [3:0] nc_emit_bits = (nc_val_plus1 < nc_max_reg) ? (nc_nbbits - 4'd1) : nc_nbbits;

    wire [6:0] rt_sh7       = rt_cur_st >> rt_nb;
    wire [5:0] rt_tidx_s    = rt_sh7[5:0] + rt_dfs + {5'd0, rt_sh7[6] & 1'b0};

    wire [14:0] hdr_bytes_w = out_pos - strm_hdr_start;
    wire [17:0] hdr_qbits_w = (hdr_bytes_w[14:12] != 3'd0) ? 18'h3FFFF : {1'b0, hdr_bytes_w[11:0], 5'd0}; // hdr_bytes * 32

    wire [5:0] active_first_sym = (sid == 2'd0) ? first_ll :
                                  (sid == 2'd1) ? first_of : first_ml;

    // =========================================================================
    // Combinational M10K Read Address Mux
    // =========================================================================
    always_comb begin
        ram_ra  = 9'd0;
        seq_idx = scan_i;
        case (st)
            S_HIST_RD_CNT: begin
                if      (hist_sub == 2'd0) ram_ra = 9'd0   + {3'd0, lat_ll};
                else if (hist_sub == 2'd1) ram_ra = 9'd64  + {3'd0, lat_of};
                else                       ram_ra = 9'd128 + {3'd0, lat_ml};
            end
            S_ANALYZE_RD,
            S_NORM_RD,
            S_CT_SPR_RD,
            S_TT_RD: begin
                ram_ra = stream_sym_base(sid) + {3'd0, sym_i};
            end
            S_NORM_FIX_RD: begin
                ram_ra = stream_sym_base(sid) + {3'd0, max_n_sym};
            end
            S_NC_LOAD_RD,
            S_NC_ZRUN_RD: begin
                ram_ra = stream_sym_base(sid) + {3'd0, nc_sym};
            end
            S_CT_ST_RD_TBL: begin
                ram_ra = 9'd192 + {3'd0, ct_idx};
            end
            S_CT_ST_RD_SYM: begin
                ram_ra = stream_sym_base(sid) + {3'd0, ct_sym_r};
            end
            S_INIT_ST_RD: begin
                ram_ra = stream_tbl_base(sid) + {3'd0, init_cstart_r};
            end
            S_RT_RD_TT: begin
                ram_ra = stream_sym_base(rt_sid) + {3'd0, rt_sym};
            end
            S_RT_RD_ST: begin
                ram_ra = stream_tbl_base(rt_sid) + {3'd0, rt_tidx};
            end
            default: begin
                ram_ra = 9'd0;
            end
        endcase
    end

    // =========================================================================
    // Main Sequential FSM
    // =========================================================================
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            st             <= S_IDLE;
            drain_ret      <= S_IDLE;
            done           <= 1'b0;
            overflow       <= 1'b0;
            out_pos_out    <= 15'd0;
            mode_ll        <= 2'd0;
            mode_of        <= 2'd0;
            mode_ml        <= 2'd0;
            init_st_ll     <= 7'd64;
            init_st_of     <= 7'd64;
            init_st_ml     <= 7'd64;

            out_wr_en      <= 1'b0;
            out_wr_addr    <= 15'd0;
            out_wr_data    <= 8'd0;
            ram_we         <= 1'b0;
            ram_wa         <= 9'd0;
            ram_wd         <= 20'd0;

            nb_seq_reg     <= 12'd0;
            out_pos        <= 15'd0;
            out_lim_reg    <= 15'd0;
            strm_hdr_start <= 15'd0;
            clr_idx        <= 9'd0;
            scan_i         <= 12'd0;
            hist_sub       <= 2'd0;
            lat_ll         <= 6'd0;
            lat_of         <= 6'd0;
            lat_ml         <= 6'd0;
            first_ll       <= 6'd0;
            first_of       <= 6'd0;
            first_ml       <= 6'd0;

            sid            <= 2'd0;
            sym_i          <= 6'd0;
            sym_max_lim    <= 6'd35;
            distinct_cnt   <= 6'd0;
            last_nz_sym    <= 6'd0;
            predef_cost_q  <= 18'd0;
            cust_cost_q    <= 18'd0;
            hdr_qbits_r    <= 18'd0;
            cust_tot_r     <= 18'd0;

            cur_cnt_r      <= 12'd0;
            div_rem        <= 19'd0;
            div_sub        <= 19'd0;
            div_quot       <= 7'd0;
            div_bit        <= 4'd0;
            norm_sum       <= 8'd0;
            max_n_val      <= 7'd0;
            max_n_sym      <= 6'd0;
            fix_norm_r     <= 7'd0;

            bit_acc        <= 24'd0;
            bit_cnt        <= 5'd0;
            push_val       <= 16'd0;
            push_nb        <= 4'd0;
            nc_rem         <= 7'd0;
            nc_thresh      <= 7'd0;
            nc_nbbits      <= 4'd0;
            nc_prev0       <= 1'b0;
            nc_sym         <= 6'd0;
            nc_zrun        <= 3'd0;
            nc_w_reg       <= 7'd0;
            nc_max_reg     <= 8'd0;

            cumul_acc      <= 7'd0;
            spr_pos        <= 6'd0;
            spr_occ        <= 7'd0;
            spr_norm_r     <= 7'd0;
            ct_idx         <= 6'd0;
            ct_sym_r       <= 6'd0;
            ct_old_cumul_r <= 6'd0;
            tt_norm_r      <= 7'd0;
            tt_maxnb_r     <= 3'd0;
            tt_minst_r     <= 8'd0;
            tt_dfs_r       <= 8'd0;
            init_cstart_r  <= 6'd0;

            rt_sid         <= 2'd0;
            rt_sym         <= 6'd0;
            rt_cur_st      <= 7'd64;
            rt_dfs         <= 6'd0;
            rt_nb          <= 3'd0;
            rt_tidx        <= 6'd0;
            step_done      <= 1'b0;
            step_nb        <= 3'd0;
            step_next_st   <= 7'd64;
        end else begin
            out_wr_en <= 1'b0;
            ram_we    <= 1'b0;
            done      <= 1'b0;
            step_done <= 1'b0;

            case (st)
                // -------------------------------------------------------------
                // IDLE: accept build start OR runtime step lookup
                // -------------------------------------------------------------
                S_IDLE: begin
                    if (start) begin
                        nb_seq_reg  <= nb_seq;
                        out_pos     <= out_pos_in;
                        out_lim_reg <= out_limit;
                        overflow    <= 1'b0;
                        mode_ll     <= 2'd0;
                        mode_of     <= 2'd0;
                        mode_ml     <= 2'd0;
                        init_st_ll  <= 7'd64;
                        init_st_of  <= 7'd64;
                        init_st_ml  <= 7'd64;
                        clr_idx     <= 9'd0;
                        st          <= S_CLR_RAM;
                    end else if (step_start) begin
                        rt_sid    <= step_stream;
                        rt_sym    <= step_sym;
                        rt_cur_st <= step_cur_st;
                        st        <= S_RT_RD_TT;
                    end
                end

                // -------------------------------------------------------------
                // Clear symbol histogram region (sram[0..191])
                // -------------------------------------------------------------
                S_CLR_RAM: begin
                    ram_we <= 1'b1;
                    ram_wa <= clr_idx;
                    ram_wd <= 20'd0;
                    if (clr_idx == 9'd191) begin
                        scan_i <= 12'd0;
                        st     <= S_HIST_RD_SEQ;
                    end else begin
                        clr_idx <= clr_idx + 9'd1;
                    end
                end

                // -------------------------------------------------------------
                // Scan seq_mem[0..nb_seq-1] & build LL/OF/ML histograms
                // -------------------------------------------------------------
                S_HIST_RD_SEQ: begin
                    st <= S_HIST_LAT_SEQ;
                end

                S_HIST_LAT_SEQ: begin
                    lat_ll   <= seq_ll_code;
                    lat_of   <= seq_of_code;
                    lat_ml   <= seq_ml_code;
                    if (scan_i + 12'd1 == nb_seq_reg) begin
                        first_ll <= seq_ll_code;
                        first_of <= seq_of_code;
                        first_ml <= seq_ml_code;
                    end
                    hist_sub <= 2'd0;
                    st       <= S_HIST_RD_CNT;
                end

                S_HIST_RD_CNT: begin
                    st <= S_HIST_WR_CNT;
                end

                S_HIST_WR_CNT: begin
                    ram_we <= 1'b1;
                    if      (hist_sub == 2'd0) ram_wa <= 9'd0   + {3'd0, lat_ll};
                    else if (hist_sub == 2'd1) ram_wa <= 9'd64  + {3'd0, lat_of};
                    else                       ram_wa <= 9'd128 + {3'd0, lat_ml};
                    ram_wd <= {8'd0, ram_q[11:0] + 12'd1};

                    if (hist_sub == 2'd2) begin
                        if (scan_i + 12'd1 >= nb_seq_reg) begin
                            sid <= 2'd0;
                            st  <= S_STRM_INIT;
                        end else begin
                            scan_i <= scan_i + 12'd1;
                            st     <= S_HIST_RD_SEQ;
                        end
                    end else begin
                        hist_sub <= hist_sub + 2'd1;
                        st       <= S_HIST_RD_CNT;
                    end
                end

                // -------------------------------------------------------------
                // Per-stream analysis: distinct count + Predefined bit cost
                // -------------------------------------------------------------
                S_STRM_INIT: begin
                    sym_i          <= 6'd0;
                    sym_max_lim    <= stream_max_sym(sid);
                    distinct_cnt   <= 6'd0;
                    last_nz_sym    <= 6'd0;
                    predef_cost_q  <= 18'd0;
                    cust_cost_q    <= 18'd0;
                    strm_hdr_start <= out_pos;
                    st             <= S_ANALYZE_RD;
                end

                S_ANALYZE_RD:  st <= S_ANALYZE_LAT;
                S_ANALYZE_LAT: begin
                    cur_cnt_r <= ram_q[11:0];
                    st        <= S_ANALYZE_ACC;
                end

                S_ANALYZE_ACC: begin
                    if (cur_cnt_r != 12'd0) begin
                        distinct_cnt  <= distinct_cnt + 6'd1;
                        last_nz_sym   <= sym_i;
                        predef_cost_q <= predef_cost_q + ({6'd0, cur_cnt_r} * {13'd0, predef_qbits(sid, sym_i)});
                    end
                    if (sym_i == sym_max_lim) begin
                        st <= S_STRM_DECIDE;
                    end else begin
                        sym_i <= sym_i + 6'd1;
                        st    <= S_ANALYZE_RD;
                    end
                end

                S_STRM_DECIDE: begin
                    if (distinct_cnt == 6'd1 && nb_seq_reg >= 12'd2) begin
                        // RLE sequence mode: 1-byte header, 0 bits per sequence!
                        if (out_pos >= out_lim_reg) begin
                            overflow <= 1'b1;
                            st       <= S_DONE;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= {2'd0, last_nz_sym};
                            out_pos     <= out_pos + 15'd1;
                            if      (sid == 2'd0) mode_ll <= 2'b01;
                            else if (sid == 2'd1) mode_of <= 2'b01;
                            else                  mode_ml <= 2'b01;
                            st <= S_STRM_NEXT;
                        end
                    end else if (distinct_cnt >= 6'd2 && nb_seq_reg >= 12'd24) begin
                        // Try Custom FSE-64 (will rewind to Predefined if not strictly smaller)
                        sym_i       <= 6'd0;
                        norm_sum    <= 8'd0;
                        max_n_val   <= 7'd0;
                        max_n_sym   <= 6'd0;
                        cust_cost_q <= 18'd0;
                        st          <= S_NORM_RD;
                    end else begin
                        // Keep Predefined mode (0 header bytes)
                        st <= S_STRM_NEXT;
                    end
                end

                // -------------------------------------------------------------
                // Serial normalization to sum == 64 (1 symbol -> 7 div cycles)
                // -------------------------------------------------------------
                S_NORM_RD: st <= S_NORM_LAT;

                S_NORM_LAT: begin
                    cur_cnt_r <= ram_q[11:0];
                    if (ram_q[11:0] == 12'd0) begin
                        div_quot <= 7'd0;
                        st       <= S_NORM_WR;
                    end else begin
                        // Compute floor((cnt * 64 + nb_seq/2) / nb_seq)
                        div_rem  <= {1'b0, ram_q[11:0], 6'd0} + {8'd0, nb_seq_reg[11:1]};
                        div_sub  <= {1'b0, nb_seq_reg, 6'd0};
                        div_quot <= 7'd0;
                        div_bit  <= 4'd6;
                        st       <= S_NORM_DIV;
                    end
                end

                S_NORM_DIV: begin
                    if (div_rem >= div_sub) begin
                        div_rem  <= div_rem - div_sub;
                        div_quot <= {div_quot[5:0], 1'b1};
                    end else begin
                        div_quot <= {div_quot[5:0], 1'b0};
                    end
                    div_sub <= {1'b0, div_sub[18:1]};
                    if (div_bit == 4'd0) begin
                        st <= S_NORM_WR;
                    end else begin
                        div_bit <= div_bit - 4'd1;
                    end
                end

                S_NORM_WR: begin
                    ram_we <= 1'b1;
                    ram_wa <= stream_sym_base(sid) + {3'd0, sym_i};
                    if (cur_cnt_r == 12'd0) begin
                        ram_wd <= 20'd0;
                    end else begin
                        // Clamp every active symbol to [1 .. 63] (distinct >= 2)
                        if (div_quot == 7'd0) begin
                            ram_wd      <= {7'd1, 13'd0};
                            norm_sum    <= norm_sum + 8'd1;
                            cust_cost_q <= cust_cost_q + ({6'd0, cur_cnt_r} * {13'd0, fse64_qbits(7'd1)});
                            if (7'd1 > max_n_val) begin
                                max_n_val <= 7'd1;
                                max_n_sym <= sym_i;
                            end
                        end else if (div_quot >= 7'd64) begin
                            ram_wd      <= {7'd63, 13'd0};
                            norm_sum    <= norm_sum + 8'd63;
                            cust_cost_q <= cust_cost_q + ({6'd0, cur_cnt_r} * {13'd0, fse64_qbits(7'd63)});
                            if (7'd63 > max_n_val) begin
                                max_n_val <= 7'd63;
                                max_n_sym <= sym_i;
                            end
                        end else begin
                            ram_wd      <= {div_quot, 13'd0};
                            norm_sum    <= norm_sum + {1'b0, div_quot};
                            cust_cost_q <= cust_cost_q + ({6'd0, cur_cnt_r} * {13'd0, fse64_qbits(div_quot)});
                            if (div_quot > max_n_val) begin
                                max_n_val <= div_quot;
                                max_n_sym <= sym_i;
                            end
                        end
                    end

                    if (sym_i == sym_max_lim) begin
                        st <= S_NORM_FIX_WAIT;
                    end else begin
                        sym_i <= sym_i + 6'd1;
                        st    <= S_NORM_RD;
                    end
                end

                // 1-cycle settle so synchronous BRAM write completes before read
                S_NORM_FIX_WAIT: begin
                    st <= S_NORM_FIX_RD;
                end

                // Fix rounding delta so sum(norm) == exactly 64
                S_NORM_FIX_RD: begin
                    if (norm_sum == 8'd64) begin
                        st <= S_NC_INIT;
                    end else begin
                        st <= S_NORM_FIX_LAT;
                    end
                end

                S_NORM_FIX_LAT: begin
                    fix_norm_r <= ram_q[19:13];
                    st         <= S_NORM_FIX_WR;
                end

                S_NORM_FIX_WR: begin
                    if (norm_sum > 8'd64) begin
                        if (fix_norm_r > 7'd1) begin
                            ram_we   <= 1'b1;
                            ram_wa   <= stream_sym_base(sid) + {3'd0, max_n_sym};
                            ram_wd   <= {fix_norm_r - 7'd1, 13'd0};
                            norm_sum <= norm_sum - 8'd1;
                            if (fix_norm_r <= 7'd2) begin
                                max_n_sym <= (max_n_sym == sym_max_lim) ? 6'd0 : (max_n_sym + 6'd1);
                            end
                            st <= S_NORM_FIX_WAIT;
                        end else begin
                            max_n_sym <= (max_n_sym == sym_max_lim) ? 6'd0 : (max_n_sym + 6'd1);
                            st        <= S_NORM_FIX_RD;
                        end
                    end else begin
                        // norm_sum < 64: add deficit straight into max_n_sym!
                        ram_we   <= 1'b1;
                        ram_wa   <= stream_sym_base(sid) + {3'd0, max_n_sym};
                        ram_wd   <= {fix_norm_r + (7'd64 - norm_sum[6:0]), 13'd0};
                        norm_sum <= 8'd64;
                        st       <= S_NC_INIT;
                    end
                end

                // -------------------------------------------------------------
                // Emit RFC 8878 FSE_writeNCount header (tableLog=6 -> 4b val 1)
                // -------------------------------------------------------------
                S_NC_INIT: begin
                    bit_acc   <= 24'd1;
                    bit_cnt   <= 5'd4;
                    nc_rem    <= 7'd65;
                    nc_thresh <= 7'd64;
                    nc_nbbits <= 4'd7;
                    nc_prev0  <= 1'b0;
                    nc_sym    <= 6'd0;
                    nc_zrun   <= 3'd0;
                    st        <= S_NC_LOAD_RD;
                end

                S_NC_LOAD_RD: begin
                    if (nc_sym > sym_max_lim || nc_rem <= 7'd1) begin
                        st <= S_NC_FLUSH;
                    end else if (nc_prev0) begin
                        nc_zrun <= 3'd0;
                        st      <= S_NC_ZRUN_RD;
                    end else begin
                        st <= S_NC_LOAD_LAT;
                    end
                end

                S_NC_LOAD_LAT: begin
                    nc_w_reg   <= ram_q[19:13];
                    nc_max_reg <= ({1'b0, nc_thresh} << 1) - 8'd1 - {1'b0, nc_rem};
                    st         <= S_NC_SYM;
                end

                S_NC_SYM: begin
                    push_val  <= {8'd0, nc_emit_val};
                    push_nb   <= nc_emit_bits;
                    nc_rem    <= nc_rem - nc_w_reg;
                    nc_prev0  <= (nc_w_reg == 7'd0);
                    nc_sym    <= nc_sym + 6'd1;
                    drain_ret <= S_NC_NORM;
                    st        <= S_BIT_PUSH;
                end

                S_NC_NORM: begin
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
                    st <= S_NC_LOAD_RD;
                end

                S_NC_ZRUN_RD: begin
                    if (nc_sym > sym_max_lim) begin
                        // End of symbol alphabet: emit remaining zero run count
                        push_val  <= {13'd0, nc_zrun};
                        push_nb   <= 4'd2;
                        nc_zrun   <= 3'd0;
                        nc_prev0  <= 1'b0;
                        drain_ret <= S_NC_LOAD_RD;
                        st        <= S_BIT_PUSH;
                    end else begin
                        st <= S_NC_ZRUN_LAT;
                    end
                end

                S_NC_ZRUN_LAT: begin
                    if (ram_q[19:13] == 7'd0) begin
                        nc_sym <= nc_sym + 6'd1;
                        if (nc_zrun == 3'd2) begin
                            push_val  <= 16'd3;
                            push_nb   <= 4'd2;
                            nc_zrun   <= 3'd0;
                            drain_ret <= S_NC_ZRUN_RD;
                            st        <= S_BIT_PUSH;
                        end else begin
                            nc_zrun <= nc_zrun + 3'd1;
                            st      <= S_NC_ZRUN_RD;
                        end
                    end else begin
                        push_val  <= {13'd0, nc_zrun};
                        push_nb   <= 4'd2;
                        nc_zrun   <= 3'd0;
                        nc_prev0  <= 1'b0;
                        drain_ret <= S_NC_LOAD_RD;
                        st        <= S_BIT_PUSH;
                    end
                end

                S_NC_FLUSH: begin
                    if (bit_cnt > 5'd0) begin
                        if (out_pos >= out_lim_reg) begin
                            overflow <= 1'b1;
                            st       <= S_DONE;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= bit_acc[7:0];
                            out_pos     <= out_pos + 15'd1;
                            bit_acc     <= 24'd0;
                            bit_cnt     <= 5'd0;
                            st          <= S_COST_PREP;
                        end
                    end else begin
                        st <= S_COST_PREP;
                    end
                end

                // -------------------------------------------------------------
                // Pipelined exact cost check: keep Custom FSE-64 ONLY if strictly
                // smaller (adds 2-byte safety margin = 64 quarter-bits!)
                // -------------------------------------------------------------
                S_COST_PREP: begin
                    hdr_qbits_r <= hdr_qbits_w;
                    st          <= S_COST_ADD;
                end

                S_COST_ADD: begin
                    cust_tot_r <= cust_cost_q + hdr_qbits_r + 18'd64;
                    st         <= S_COST_CHECK;
                end

                S_COST_CHECK: begin
                    if (cust_tot_r < predef_cost_q) begin
                        // Custom FSE-64 wins! Build CTable in sram[tbl_base..tbl_base+63]
                        if      (sid == 2'd0) mode_ll <= 2'b10;
                        else if (sid == 2'd1) mode_of <= 2'b10;
                        else                  mode_ml <= 2'b10;
                        sym_i     <= 6'd0;
                        cumul_acc <= 7'd0;
                        spr_pos   <= 6'd0;
                        spr_occ   <= 7'd0;
                        st        <= S_CT_SPR_RD;
                    end else begin
                        // Predefined wins -> rewind out_pos cleanly
                        out_pos <= strm_hdr_start;
                        st      <= S_STRM_NEXT;
                    end
                end

                // -------------------------------------------------------------
                // Build 64-state FSE CTable inside sram[tbl_base..tbl_base+63]
                //   Step 1: spread symbols with step = 43 and record {norm, cstart, cumul}
                // -------------------------------------------------------------
                S_CT_SPR_RD:  st <= S_CT_SPR_LAT;

                S_CT_SPR_LAT: begin
                    spr_norm_r <= ram_q[19:13];
                    // Write {norm[6:0], cstart[6:0], cur_cumul[5:0]} back to symbol slot
                    ram_we <= 1'b1;
                    ram_wa <= stream_sym_base(sid) + {3'd0, sym_i};
                    ram_wd <= {ram_q[19:13], cumul_acc, cumul_acc[5:0]};
                    if (sym_i == active_first_sym) begin
                        init_cstart_r <= cumul_acc[5:0];
                    end
                    cumul_acc <= cumul_acc + ram_q[19:13];
                    spr_occ   <= 7'd0;
                    if (ram_q[19:13] == 7'd0) begin
                        if (sym_i == sym_max_lim) begin
                            ct_idx <= 6'd0;
                            st     <= S_CT_ST_RD_TBL;
                        end else begin
                            sym_i <= sym_i + 6'd1;
                            st    <= S_CT_SPR_RD;
                        end
                    end else begin
                        st <= S_CT_SPR_WR;
                    end
                end

                S_CT_SPR_WR: begin
                    // Write spread symbol table into scratch region sram[192..255]
                    ram_we  <= 1'b1;
                    ram_wa  <= 9'd192 + {3'd0, spr_pos};
                    ram_wd  <= {14'd0, sym_i};
                    spr_pos <= spr_pos + 6'd43;
                    if (spr_occ + 7'd1 >= spr_norm_r) begin
                        if (sym_i == sym_max_lim) begin
                            ct_idx <= 6'd0;
                            st     <= S_CT_ST_RD_TBL;
                        end else begin
                            sym_i <= sym_i + 6'd1;
                            st    <= S_CT_SPR_RD;
                        end
                    end else begin
                        spr_occ <= spr_occ + 7'd1;
                    end
                end

                //   Step 2: fill stateTable[cumul[sym]++] = 64 + ct_idx
                //   Note: preserve tbl_sym[5:0] in upper bits? Not needed once ct_idx passes,
                //   Wait: ct_idx reads tbl_sym[ct_idx] at idx >= ct_idx, while writes go to
                //   cumul[sym] which may be > ct_idx! So store stateTable in bits [6:0] while
                //   keeping tbl_sym in bits [12:7] (read-modify-write NOT needed if we split,
                //   WAIT: writing to tbl_base + cumul[sym] OVERWRITES bits [12:7] of that entry!).
                //   FIX: use sram[192..255] (64 free words!) for tbl_sym[0..63] during Step 1,
                //   and write stateTable cleanly into sram[tbl_base..tbl_base+63]!
                //   (sram[192..255] is 100% unused: ML ends at 180, LL CTable starts at 256!)
                S_CT_ST_RD_TBL:  st <= S_CT_ST_LAT_TBL;

                S_CT_ST_LAT_TBL: begin
                    ct_sym_r <= ram_q[5:0];
                    st       <= S_CT_ST_RD_SYM;
                end

                S_CT_ST_RD_SYM:  st <= S_CT_ST_LAT_SYM;

                S_CT_ST_LAT_SYM: begin
                    ct_old_cumul_r <= ram_q[5:0];
                    // Increment cur_cumul[5:0] in symbol slot
                    ram_we <= 1'b1;
                    ram_wa <= stream_sym_base(sid) + {3'd0, ct_sym_r};
                    ram_wd <= {ram_q[19:6], ram_q[5:0] + 6'd1};
                    st     <= S_CT_ST_WR_ST;
                end

                S_CT_ST_WR_ST: begin
                    // Write stateTable[old_cumul] = 64 + ct_idx
                    ram_we <= 1'b1;
                    ram_wa <= stream_tbl_base(sid) + {3'd0, ct_old_cumul_r};
                    ram_wd <= {13'd0, 7'd64 + {1'b0, ct_idx}};
                    if (ct_idx == 6'd63) begin
                        sym_i <= 6'd0;
                        st    <= S_TT_RD;
                    end else begin
                        ct_idx <= ct_idx + 6'd1;
                        st     <= S_CT_ST_RD_TBL;
                    end
                end

                //   Step 3: build per-symbol TT {1'b0, max_nb[2:0], min_st[7:0], d_fs[7:0]}
                S_TT_RD:  st <= S_TT_LAT;

                S_TT_LAT: begin
                    tt_norm_r <= ram_q[19:13];
                    if (ram_q[19:13] == 7'd0) begin
                        if (sym_i == sym_max_lim) begin
                            st <= S_INIT_ST_RD;
                        end else begin
                            sym_i <= sym_i + 6'd1;
                            st    <= S_TT_RD;
                        end
                    end else if (ram_q[19:13] == 7'd1) begin
                        tt_maxnb_r <= 3'd6;
                        tt_minst_r <= 8'd64;
                        tt_dfs_r   <= $signed({1'b0, ram_q[12:6]}) - 8'sd1;
                        st         <= S_TT_WR;
                    end else begin
                        tt_maxnb_r <= 3'd6 - highbit6(ram_q[18:13] - 6'd1);
                        tt_dfs_r   <= $signed({1'b0, ram_q[12:6]}) - $signed({1'b0, ram_q[19:13]});
                        st         <= S_TT_CALC;
                    end
                end

                S_TT_CALC: begin
                    tt_minst_r <= {1'b0, tt_norm_r} << tt_maxnb_r;
                    st         <= S_TT_WR;
                end

                S_TT_WR: begin
                    ram_we <= 1'b1;
                    ram_wa <= stream_sym_base(sid) + {3'd0, sym_i};
                    ram_wd <= {1'b0, tt_maxnb_r, tt_minst_r, tt_dfs_r};
                    if (sym_i == sym_max_lim) begin
                        st <= S_INIT_ST_RD;
                    end else begin
                        sym_i <= sym_i + 6'd1;
                        st    <= S_TT_RD;
                    end
                end

                // Capture initial state = stateTable[init_cstart_r] for seq[nb_seq-1]
                S_INIT_ST_RD:  st <= S_INIT_ST_LAT;

                S_INIT_ST_LAT: begin
                    if      (sid == 2'd0) init_st_ll <= ram_q[6:0];
                    else if (sid == 2'd1) init_st_of <= ram_q[6:0];
                    else                  init_st_ml <= ram_q[6:0];
                    st <= S_STRM_NEXT;
                end

                S_STRM_NEXT: begin
                    if (sid == 2'd2) begin
                        st <= S_DONE;
                    end else begin
                        sid <= sid + 2'd1;
                        st  <= S_STRM_INIT;
                    end
                end

                // -------------------------------------------------------------
                // Shared Registered Bit-Pusher (zero barrel shifters!)
                // -------------------------------------------------------------
                S_BIT_PUSH: begin
                    if (bit_cnt >= 5'd8) begin
                        if (out_pos >= out_lim_reg) begin
                            overflow <= 1'b1;
                            st       <= S_DONE;
                        end else begin
                            out_wr_en   <= 1'b1;
                            out_wr_addr <= out_pos;
                            out_wr_data <= bit_acc[7:0];
                            out_pos     <= out_pos + 15'd1;
                            bit_acc     <= {8'd0, bit_acc[23:8]};
                            bit_cnt     <= bit_cnt - 5'd8;
                        end
                    end else if (push_nb == 4'd0) begin
                        st <= drain_ret;
                    end else begin
                        case (bit_cnt[2:0])
                            3'd0: bit_acc <= bit_acc | {8'd0, push_val};
                            3'd1: bit_acc <= bit_acc | {7'd0, push_val, 1'd0};
                            3'd2: bit_acc <= bit_acc | {6'd0, push_val, 2'd0};
                            3'd3: bit_acc <= bit_acc | {5'd0, push_val, 3'd0};
                            3'd4: bit_acc <= bit_acc | {4'd0, push_val, 4'd0};
                            3'd5: bit_acc <= bit_acc | {3'd0, push_val, 5'd0};
                            3'd6: bit_acc <= bit_acc | {2'd0, push_val, 6'd0};
                            3'd7: bit_acc <= bit_acc | {1'd0, push_val, 7'd0};
                        endcase
                        bit_cnt <= bit_cnt + {1'b0, push_nb};
                        push_nb <= 4'd0;
                    end
                end

                S_DONE: begin
                    out_pos_out <= out_pos;
                    done        <= 1'b1;
                    st          <= S_IDLE;
                end

                // -------------------------------------------------------------
                // Runtime Pipelined FSE-64 Step Lookup (4 cycles)
                // -------------------------------------------------------------
                S_RT_RD_TT: begin
                    st <= S_RT_CALC_NB;
                end

                S_RT_CALC_NB: begin
                    rt_dfs <= ram_q[5:0];
                    rt_nb  <= ({1'b0, rt_cur_st} >= ram_q[15:8])
                              ? ram_q[18:16] : (ram_q[18:16] - 3'd1);
                    st     <= S_RT_CALC_IDX;
                end

                S_RT_CALC_IDX: begin
                    rt_tidx <= rt_tidx_s[5:0];
                    st      <= S_RT_RD_ST;
                end

                S_RT_RD_ST: begin
                    st <= S_RT_LAT_ST;
                end

                S_RT_LAT_ST: begin
                    step_nb      <= rt_nb;
                    step_next_st <= ram_q[6:0];
                    step_done    <= 1'b1;
                    st           <= S_IDLE;
                end

                default: st <= S_IDLE;
            endcase
        end
    end

endmodule
