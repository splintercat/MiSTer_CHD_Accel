// =============================================================================
// flac_enc.sv — RFC 9639 Hardware FLAC Frame Encoder for CHD `cdfl` Audio Hunks
//
// v1.9 DSP-Accelerated LPC-12 Upgrade:
//   Encodes one 2,352-stereo-sample (9,408-byte) 16-bit 44.1 kHz Redbook CD
//   audio block into a 100% standard FLAC Subset raw frame (header + CRC-8 +
//   2 subframes + CRC-16, exact format required by CHD v5 `cdfl`).
//
// Features:
//   - Evaluates all 4 stereo decorrelation modes in parallel (Independent L/R,
//     Left/Side, Right/Side, Mid/Side)
//   - Pass 1/2: CONSTANT + FIXED 0..4 + adaptive 8-partition Rice/Rice2
//   - Pass 2B (NEW v1.9): DSP-Accelerated Welch-windowed Autocorrelation
//     R[0..12] -> Fixed-Point Q24 Levinson-Durbin (orders 1..12 with AIC/MDL
//     order selection) -> RFC 9639 Subset-safe QLP quantization (12-bit for
//     16-bit channels, 11-bit for 17-bit Side -> guaranteed <= 32-bit math!) ->
//     12-tap pipelined DSP FIR residual + exact 8-partition Rice-8 bit-cost
//     comparison (emits LPC ONLY when strictly smaller than FIXED/VERBATIM!)
//   - Shares 13 signed 18x18 DSP multipliers across Autocorrelation & FIR
//     (~18-22 Cyclone V DSP blocks total, 0 extra M10K BRAMs, >125 MHz Fmax)
// =============================================================================
`timescale 1ns/1ps

module flac_enc (
    input  logic        clk,
    input  logic        reset,

    // Input sample RAM write port (2,352 stereo samples: {L[15:0], R[15:0]}, signed 16-bit)
    input  logic        in_wr_en,
    input  logic [11:0] in_wr_addr,  // 0..2351
    input  logic [31:0] in_wr_data,  // [31:16]=Left signed16, [15:0]=Right signed16

    // Control
    input  logic        start,
    input  logic [7:0]  frame_num,   // 0 for first frame in hunk, 1 for second frame
    output logic        busy,
    output logic        done,
    output logic [13:0] out_len,     // encoded FLAC frame bytes (<= 10,000 B)

    // Output byte RAM read port (1-cycle synchronous read latency)
    input  logic [13:0] out_rd_addr,
    output logic [7:0]  out_rd_data
);

    localparam int BLOCK_SAMPLES = 2352;
    localparam int PART_SAMPLES  = 294;   // 2352 / 8 (partition_order = 3)
    localparam int NUM_PARTS     = 8;

    // =========================================================================
    // Input Stereo Sample BRAM (2,352 x 32-bit, single-port write / sync read)
    // =========================================================================
    (* ramstyle = "M10K" *)
    logic [31:0] sample_ram [0:4095];
    logic [11:0] rd_sample_addr;
    logic [31:0] rd_sample_q;

    always_ff @(posedge clk) begin
        if (in_wr_en) begin
            sample_ram[in_wr_addr] <= in_wr_data;
        end
        rd_sample_q <= sample_ram[rd_sample_addr];
    end

    // Registered stereo channel decorrelation right after M10K read (~2.5 ns!)
    logic signed [16:0] ch_s_r [0:3]; // 0=L, 1=R, 2=Mid, 3=Side
    always_ff @(posedge clk) begin
        logic signed [15:0] rl, rr;
        rl = $signed(rd_sample_q[31:16]);
        rr = $signed(rd_sample_q[15:0]);
        ch_s_r[0] <= {rl[15], rl};
        ch_s_r[1] <= {rr[15], rr};
        ch_s_r[2] <= ($signed({rl[15], rl}) + $signed({rr[15], rr})) >>> 1;
        ch_s_r[3] <= $signed({rl[15], rl}) - $signed({rr[15], rr});
    end

    // =========================================================================
    // Output FLAC Byte BRAM (12,288 x 8-bit, plenty for worst-case 9,720 B)
    // =========================================================================
    (* ramstyle = "M10K" *)
    logic [7:0] out_ram [0:12287];
    logic        out_wr_en;
    logic [13:0] out_wr_addr;
    logic [7:0]  out_wr_data;

    always_ff @(posedge clk) begin
        if (out_wr_en) begin
            out_ram[out_wr_addr] <= out_wr_data;
        end
        out_rd_data <= out_ram[out_rd_addr];
    end

    // =========================================================================
    // CRC-8 (poly 0x07), CRC-16 (poly 0x8005), ZigZag, and Rice Helpers
    // =========================================================================
    function automatic logic [7:0] crc8_byte(input logic [7:0] crc, input logic [7:0] d);
        logic [7:0] c;
        int i;
        c = crc ^ d;
        for (i = 0; i < 8; i = i + 1) begin
            c = c[7] ? ({c[6:0], 1'b0} ^ 8'h07) : {c[6:0], 1'b0};
        end
        return c;
    endfunction

    function automatic logic [15:0] crc16_byte(input logic [15:0] crc, input logic [7:0] d);
        logic [15:0] c;
        int i;
        c = crc ^ {d, 8'h00};
        for (i = 0; i < 8; i = i + 1) begin
            c = c[15] ? ({c[14:0], 1'b0} ^ 16'h8005) : {c[14:0], 1'b0};
        end
        return c;
    endfunction

    function automatic logic [21:0] zigzag22(input logic signed [21:0] r);
        if (r[21]) return {~r[20:0], 1'b1};
        else       return { r[20:0], 1'b0};
    endfunction

    function automatic logic [4:0] floor_log2_22(input logic [21:0] x);
        int i;
        logic [4:0] res;
        res = 5'd0;
        for (i = 1; i < 22; i = i + 1) begin
            if (x[i]) res = i[4:0];
        end
        return res;
    endfunction

    function automatic logic [5:0] floor_log2_47(input logic [46:0] x);
        int i;
        logic [5:0] res;
        res = 6'd0;
        for (i = 1; i < 47; i = i + 1) begin
            if (x[i]) res = i[5:0];
        end
        return res;
    endfunction

    // Approximate avg_u = sum_u / 294 ~= (sum_u * 7) >> 11  (error < 0.5%)
    function automatic logic [4:0] pick_rice_k(
        input logic [31:0] sum_u,
        input logic [21:0] max_u
    );
        /* verilator lint_off UNUSED */
        logic [34:0] prod;
        /* verilator lint_on UNUSED */
        logic [21:0] avg_u;
        logic [4:0]  k_avg;
        logic [4:0]  k_max;
        logic [4:0]  k_lim;
        logic [4:0]  k;
        prod  = {3'd0, sum_u} + {2'd0, sum_u, 1'b0} + {1'd0, sum_u, 2'b00};
        avg_u = prod[32:11];
        k_avg = (avg_u <= 22'd1) ? 5'd0 : floor_log2_22(avg_u);

        // Guarantee max_u >> k <= 31 (at most 31 unary zero bits per sample)
        k_max = (max_u <= 22'd31) ? 5'd0 : (floor_log2_22(max_u) - 5'd4);
        k     = (k_avg > k_max) ? k_avg : k_max;
        k_lim = (k > 5'd22) ? 5'd22 : k;
        return k_lim;
    endfunction

    // 0-DSP multiply: 294 * v (v in 1..23) = (256 + 32 + 4 + 2) * v
    function automatic logic [31:0] mul294_u6(input logic [5:0] v);
        return {18'd0, v, 8'd0} + {21'd0, v, 5'd0} + {24'd0, v, 2'd0} + {25'd0, v, 1'd0};
    endfunction

    // =========================================================================
    // Main FSM States
    // =========================================================================
    typedef enum logic [6:0] {
        S_IDLE,
        // Pass 1: 2-cycle BRAM+decorr prefetch -> pipelined 2,352-sample scan -> sequential decide
        S_P1_PRE0,
        S_P1_PRE1,
        S_P1_SCAN,
        S_P1_FLUSH,
        S_P1_DEC_ORD,
        S_P1_DEC_SUM,
        S_P1_DEC_WIN,
        // Pass 2: 2-cycle prefetch -> pipelined 2,352-sample partition scan -> sequential decide
        S_P2_PRE0,
        S_P2_PRE1,
        S_P2_SCAN,
        S_P2_FLUSH,
        S_P2_DEC_MUX,
        S_P2_DEC_K,
        S_P2_DEC_COST,
        S_P2_DEC_FIN,
        // Pass 2B (v1.9): DSP-Accelerated LPC-12 Evaluator per Subframe (sf = 0, 1)
        S_LPC_START,
        S_LPC_AC_PRE0,
        S_LPC_AC_PRE1,
        S_LPC_AC_SCAN,
        S_LPC_AC_FLUSH,
        S_LPC_NORM_INIT,
        S_LPC_NORM_RD,
        S_LPC_NORM_SH,
        S_LPC_NORM_ST,
        S_LPC_LD_INIT_M,
        S_LPC_LD_DOT_M,
        S_LPC_LD_DOT_M2,
        S_LPC_LD_DOT_A,
        S_LPC_LD_DIV_PREP,
        S_LPC_LD_DIV,
        S_LPC_LD_DIV_END,
        S_LPC_LD_UPD_M,
        S_LPC_LD_UPD_M2,
        S_LPC_LD_UPD_A,
        S_LPC_LD_ERR1,
        S_LPC_LD_CPY_A,
        S_LPC_LD_ERR2W,
        S_LPC_LD_ERR3,
        S_LPC_LD_ERR3W,
        S_LPC_LD_ERR3W2,
        S_LPC_LD_ERR4,
        S_LPC_LD_ERR5,
        S_LPC_LD_CPY_BEST,
        S_LPC_LD_NEXT_M,
        S_LPC_QUANT_MAX_RD,
        S_LPC_QUANT_MAX_ABS,
        S_LPC_QUANT_MAX_CMP,
        S_LPC_QUANT_SH_INIT,
        S_LPC_QUANT_SH,
        S_LPC_QUANT_RD,
        S_LPC_QUANT_SHIFT,
        S_LPC_QUANT_ST,
        S_LPC_FIR_PRE0,
        S_LPC_FIR_PRE1,
        S_LPC_FIR_SCAN,
        S_LPC_FIR_FLUSH,
        S_LPC_DEC_MUX,
        S_LPC_DEC_K,
        S_LPC_DEC_COST,
        S_LPC_DEC_FIN,
        S_LPC_NEXT_SF,
        // Pass 3: emit 8-byte frame header + 2 subframes + byte align + 2-byte CRC-16
        S_HDR_EMIT,
        S_SUB_HDR,
        S_SUB_CONST,
        S_SUB_VERB_PRE0,
        S_SUB_VERB_PRE1,
        S_SUB_VERB_LOOP,
        S_SUB_FIXED_WARM_PRE0,
        S_SUB_FIXED_WARM_PRE1,
        S_SUB_FIXED_WARM,
        S_SUB_LPC_HDR,
        S_SUB_LPC_COEFF,
        S_SUB_FIXED_RICE_HDR,
        S_SUB_FIXED_PART_HDR,
        S_SUB_FIXED_RES_PRE,
        S_SUB_LPC_PIPE1,
        S_SUB_LPC_PIPE2,
        S_SUB_LPC_PIPE3,
        S_SUB_FIXED_RES_SHIFT,
        S_SUB_FIXED_RES_Q,
        S_SUB_FIXED_RES_REM,
        S_SUB_NEXT,
        S_ALIGN,
        S_CRC_HI,
        S_CRC_LO,
        S_DONE
    } state_t;

    state_t state;

    // Sample index & partition counters
    logic [11:0] s_idx;
    logic [11:0] p_idx;       // Pipeline stage 2 sample index (trails s_idx by 1)
    logic        p_valid;     // Pipeline stage 2 valid flag
    logic [2:0]  part_idx;
    logic [8:0]  part_rem;
    logic [7:0]  frame_num_r;

    // Sequential decision loop indices
    logic [1:0]  dec_c;
    logic [2:0]  dec_o;
    logic        dec_sf;
    logic [2:0]  dec_m;

    // -------------------------------------------------------------------------
    // Pass 1 state: 4 channels (0=L, 1=R, 2=Mid, 3=Side) x 5 FIXED orders (0..4)
    // -------------------------------------------------------------------------
    logic signed [16:0] p1_hist   [0:3][0:3]; // s[n-1], s[n-2], s[n-3], s[n-4]
    logic [21:0]        p1_zu_r   [0:3][0:4]; // Pipeline stage register: zigzag(|res|)
    logic [33:0]        p1_sum    [0:3][0:4]; // Accumulated L1 norm per (ch, order)
    logic signed [16:0] p1_first  [0:3];
    logic [3:0]         p1_const;

    // Combinational FIXED residuals computed purely from REGISTERED ch_s_r & p1_hist (~4.0 ns!)
    logic signed [21:0] ch_res [0:3][0:4];

    always_comb begin
        for (int c = 0; c < 4; c = c + 1) begin
            logic signed [21:0] s0, s1, s2, s3, s4;
            s0 = {{5{ch_s_r[c][16]}}, ch_s_r[c]};
            s1 = {{5{p1_hist[c][0][16]}}, p1_hist[c][0]};
            s2 = {{5{p1_hist[c][1][16]}}, p1_hist[c][1]};
            s3 = {{5{p1_hist[c][2][16]}}, p1_hist[c][2]};
            s4 = {{5{p1_hist[c][3][16]}}, p1_hist[c][3]};

            ch_res[c][0] = s0;
            ch_res[c][1] = s0 - s1;
            ch_res[c][2] = s0 - (s1 <<< 1) + s2;
            ch_res[c][3] = s0 - ((s1 <<< 1) + s1) + ((s2 <<< 1) + s2) - s3;
            ch_res[c][4] = s0 - (s1 <<< 2) + ((s2 <<< 2) + (s2 <<< 1)) - (s3 <<< 2) + s4;
        end
    end

    // Registered Pass 1 decision intermediates
    logic [2:0]  p1_best_ord [0:3];
    logic [33:0] p1_best_sum [0:3];
    logic [34:0] cost_indep_r, cost_ls_r, cost_rs_r, cost_ms_r;

    // Pass 1/2/2B winning decisions
    logic [3:0]         chan_assign;     // FLAC header channel assignment (1, 8, 9, or 10)
    logic [1:0]         win_ch   [0:1];  // Which of 0..3 (L,R,M,S) for subframe 0 and subframe 1
    logic [2:0]         win_ord  [0:1];  // Best fixed order 0..4 for subframe 0 and 1
    logic [1:0]         win_mode [0:1];  // 0=CONST, 1=VERBATIM, 2=FIXED, 3=LPC
    logic signed [16:0] win_const_val [0:1];
    logic [4:0]         win_bps  [0:1];  // 16 or 17

    // Winning LPC-12 parameters per subframe
    logic [3:0]         lpc_win_ord   [0:1]; // 1..12
    logic [3:0]         lpc_win_shift [0:1]; // 0..15
    logic [3:0]         lpc_win_prec  [0:1]; // 11 or 12
    logic signed [11:0] lpc_win_coeff [0:1][0:11];

    // Pass 2 state: 2 winning subframes x 8 partitions + scalar running accumulators
    logic [21:0] p2_zu_r     [0:1];
    logic [31:0] p2_acc_sum  [0:1];
    logic [21:0] p2_acc_max  [0:1];
    logic [31:0] p2_part_sum [0:1][0:7];
    logic [21:0] p2_part_max [0:1][0:7];
    logic [4:0]  p2_k        [0:1][0:7];
    logic [1:0]  p2_rice2;
    logic [31:0] p2_bits_acc [0:1];
    logic [4:0]  dec_k_r;
    logic [31:0] dec_sum_r;
    logic [21:0] dec_max_r;

    // =========================================================================
    // Pass 2B: DSP-Accelerated LPC-12 Pipeline & Levinson-Durbin State
    // =========================================================================
    logic        lpc_sf;
    logic [1:0]  lpc_ch;
    logic [3:0]  lpc_cur_ord;
    logic [3:0]  lpc_cur_shift;
    logic [3:0]  lpc_cur_prec;
    logic signed [11:0] lpc_cur_coeff [0:11];
    logic signed [16:0] lpc_hist      [0:11]; // s[n-1]..s[n-12]

    // Welch window + autocorrelation pipeline
    logic [4:0]         ac_v;       // 5-stage pipeline valid shift register
    logic [2:0]         ac_flush_cnt;
    logic signed [12:0] w_d_r;      // s_idx - 1176 (-1176..+1175)
    logic [23:0]        w_d2_r;     // d * d (<= 1,382,976)
    /* verilator lint_off UNUSED */
    logic [39:0]        w_scaled_r; // d2 * 24843 (bits [35:20] = 0..32766)
    /* verilator lint_on UNUSED */
    logic signed [16:0] ac_s0, ac_s1, ac_s2;
    logic signed [17:0] xw_d [0:12]; // windowed sample delay line
    logic signed [47:0] ac_r [0:12]; // 48-bit signed autocorrelation lags R[0..12]

    // Shared 13x signed 18x18 DSP multiplier bank (Autocorrelation OR 12-tap FIR!)
    wire mul_use_ac = (state == S_LPC_AC_SCAN || state == S_LPC_AC_FLUSH);
    logic signed [17:0] mul_a [0:12];
    logic signed [17:0] mul_b [0:12];
    logic signed [35:0] mul_p [0:12];

    always_comb begin
        for (int k = 0; k < 13; k = k + 1) begin
            if (mul_use_ac) begin
                mul_a[k] = xw_d[0];
                mul_b[k] = xw_d[k];
            end else if (k < 12) begin
                mul_a[k] = {lpc_hist[k][16], lpc_hist[k]};
                mul_b[k] = {{6{lpc_cur_coeff[k][11]}}, lpc_cur_coeff[k]};
            end else begin
                mul_a[k] = 18'sd0;
                mul_b[k] = 18'sd0;
            end
        end
    end

    // Pipelined 12-tap FIR 3-stage adder tree (runs continuously on mul_p[0..11], >140 MHz!)
    logic signed [33:0] fir_s1 [0:5];
    logic signed [33:0] fir_s2 [0:2];

    always_ff @(posedge clk) begin
        for (int k = 0; k < 13; k = k + 1) begin
            mul_p[k] <= mul_a[k] * mul_b[k];
        end
        for (int k = 0; k < 6; k = k + 1) begin
            fir_s1[k] <= $signed(mul_p[2*k][33:0]) + $signed(mul_p[2*k + 1][33:0]);
        end
        fir_s2[0] <= fir_s1[0] + fir_s1[1];
        fir_s2[1] <= fir_s1[2] + fir_s1[3];
        fir_s2[2] <= fir_s1[4] + fir_s1[5];
    end

    // Combinational Stage-4 FIR sum + shift (fed from registered fir_s2[0..2])
    wire signed [33:0] fir_sum3_w   = fir_s2[0] + fir_s2[1] + fir_s2[2];
    wire signed [33:0] fir_pred_w   = fir_sum3_w >>> lpc_cur_shift;

    // FIR scan alignment shift registers (tracks sample & valid across 4-stage FIR pipeline)
    logic signed [16:0] fir_s_pipe [0:2];
    logic [2:0]         fir_v_pipe;   // bit 2 = sample >= lpc_cur_ord (active residual)
    logic [2:0]         fir_a_pipe;   // bit 2 = any valid sample 0..2351
    logic [2:0]         fir_flush_cnt;
    logic               lpc_zu_valid;
    logic [21:0]        lpc_zu_r;
    logic               lpc_ovf;

    // LPC Pass-2 partition accumulators & Rice parameters
    logic [31:0] lpc_acc_sum;
    logic [21:0] lpc_acc_max;
    logic [31:0] lpc_part_sum [0:7];
    logic [21:0] lpc_part_max [0:7];
    logic [4:0]  lpc_k        [0:7];
    logic        lpc_rice2;
    logic [31:0] lpc_bits_acc;

    // Levinson-Durbin Q24 sequential solver (1 shared 32x32 signed DSP multiply)
    logic [5:0]         ld_msb;
    logic signed [31:0] ld_rnorm  [0:12];
    logic signed [31:0] ld_a      [1:12];
    logic signed [31:0] ld_tmp    [1:12];
    logic signed [31:0] ld_best_a [1:12];
    logic signed [31:0] ld_e;
    logic signed [31:0] ld_best_e;
    logic [3:0]         ld_best_ord;
    logic [3:0]         ld_m;
    logic [3:0]         ld_j;
    logic signed [63:0] ld_acc;
    logic signed [31:0] ld_k;

    logic signed [31:0] ld_mul_a;
    logic signed [31:0] ld_mul_b;
    /* verilator lint_off UNUSED */
    logic signed [63:0] ld_mul_p;
    logic signed [63:0] ld_mul_p2;
    /* verilator lint_on UNUSED */
    always_ff @(posedge clk) begin
        ld_mul_p  <= ld_mul_a * ld_mul_b;
        ld_mul_p2 <= ld_mul_p;
    end

    // Serial 25-cycle restoring divider for k_m = ld_acc / ld_e
    logic        div_neg;
    logic [63:0] div_rem;
    logic [63:0] div_shifted_den;
    logic [24:0] div_q;
    logic [4:0]  div_bit;

    // Sequential normalization, error threshold, and quantization shift helpers
    // (eliminates variable 48-bit & 32-bit barrel shifters for 100 MHz closure)
    logic signed [47:0] norm_val;
    logic [5:0]         norm_cnt;
    logic               norm_rsh;
    logic signed [31:0] ld_e_thresh;
    logic [31:0]        q_max_a;
    logic [31:0]        q_abs_a;
    logic [31:0]        q_max_qlp;
    logic [31:0]        q_test_a;
    logic signed [31:0] q_cur_a;
    logic [4:0]         q_sh_cnt;

    // Pass 3 bitstream packer (64-bit MSB-first accumulator; flushes registered top byte!)
    logic [63:0] bit_buf;
    logic [6:0]  bit_cnt;         // 0..64 valid bits in MSB of bit_buf
    logic [13:0] byte_ptr;
    logic [7:0]  hdr_crc8;
    logic [15:0] frm_crc16;
    logic [3:0]  hdr_step;

    // Pass 3 subframe emitter state
    logic        cur_sf;          // 0 or 1
    logic [1:0]  cur_ch;
    logic [1:0]  cur_mode;
    logic [3:0]  cur_ord;         // 0..4 for FIXED, 1..12 for LPC
    logic [4:0]  cur_bps;
    logic [3:0]  lpc_coeff_idx;
    logic signed [16:0] lpc_emit_s;
    logic [21:0] cur_u;
    logic [4:0]  cur_k;
    logic [21:0] cur_q;
    logic [21:0] cur_rem;

    function automatic logic signed [21:0] pick_res(
        input logic [1:0] c,
        input logic [2:0] ord
    );
        case (ord)
            3'd0:    return ch_res[c][0];
            3'd1:    return ch_res[c][1];
            3'd2:    return ch_res[c][2];
            3'd3:    return ch_res[c][3];
            default: return ch_res[c][4];
        endcase
    endfunction

    wire bit_flush_ready = (bit_cnt <= 7'd32);

    // Combinational Welch window weight & FIR residual helpers (Quartus 17.0.2 friendly)
    wire [15:0]        w_val_w     = 16'd32767 - w_scaled_r[35:20];
    /* verilator lint_off UNUSED */
    wire signed [35:0] w_prod_w    = $signed({ac_s2[16], ac_s2}) * $signed({2'b00, w_val_w});
    wire signed [33:0] fir_res_w   = {{17{fir_s_pipe[2][16]}}, fir_s_pipe[2]} - fir_pred_w;
    wire signed [33:0] emit_res_w  = {{17{lpc_emit_s[16]}}, lpc_emit_s} - fir_pred_w;
    /* verilator lint_on UNUSED */
    wire [31:0]        lpc_verb_th = (win_bps[lpc_sf] == 5'd17) ? 32'd40000 : 32'd37640;

    always_ff @(posedge clk) begin : main_fsm
        logic        push_en;
        logic [5:0]  push_nbits; // 1..32
        logic [31:0] push_val;   // right-aligned bits
        if (reset) begin
            state          <= S_IDLE;
            busy           <= 1'b0;
            done           <= 1'b0;
            out_len        <= 14'd0;
            rd_sample_addr <= 12'd0;
            out_wr_en      <= 1'b0;
            out_wr_addr    <= 14'd0;
            out_wr_data    <= 8'd0;
            s_idx          <= 12'd0;
            p_idx          <= 12'd0;
            p_valid        <= 1'b0;
            part_idx       <= 3'd0;
            part_rem       <= 9'd0;
            frame_num_r    <= 8'd0;
            dec_c          <= 2'd0;
            dec_o          <= 3'd0;
            dec_sf         <= 1'b0;
            dec_m          <= 3'd0;
            chan_assign    <= 4'd1;
            bit_buf        <= 64'd0;
            bit_cnt        <= 7'd0;
            byte_ptr       <= 14'd0;
            hdr_crc8       <= 8'd0;
            frm_crc16      <= 16'd0;
            hdr_step       <= 4'd0;
            cur_sf         <= 1'b0;
            cur_ch         <= 2'd0;
            cur_mode       <= 2'd0;
            cur_ord        <= 4'd0;
            cur_bps        <= 5'd16;
            lpc_coeff_idx  <= 4'd0;
            lpc_emit_s     <= 17'sd0;
            cur_u          <= 22'd0;
            cur_k          <= 5'd0;
            cur_q          <= 22'd0;
            cur_rem        <= 22'd0;
            p1_const       <= 4'hF;
            p2_rice2       <= 2'b00;
            cost_indep_r   <= 35'd0;
            cost_ls_r      <= 35'd0;
            cost_rs_r      <= 35'd0;
            cost_ms_r      <= 35'd0;
            dec_k_r        <= 5'd0;
            dec_sum_r      <= 32'd0;
            dec_max_r      <= 22'd0;

            lpc_sf         <= 1'b0;
            lpc_ch         <= 2'd0;
            lpc_cur_ord    <= 4'd0;
            lpc_cur_shift  <= 4'd0;
            lpc_cur_prec   <= 4'd12;
            ac_v           <= 5'd0;
            ac_flush_cnt   <= 3'd0;
            w_d_r          <= 13'sd0;
            w_d2_r         <= 24'd0;
            w_scaled_r     <= 40'd0;
            ac_s0          <= 17'sd0;
            ac_s1          <= 17'sd0;
            ac_s2          <= 17'sd0;
            fir_v_pipe     <= 3'd0;
            fir_a_pipe     <= 3'd0;
            fir_flush_cnt  <= 3'd0;
            lpc_zu_valid   <= 1'b0;
            lpc_zu_r       <= 22'd0;
            lpc_ovf        <= 1'b0;
            lpc_acc_sum    <= 32'd0;
            lpc_acc_max    <= 22'd0;
            lpc_rice2      <= 1'b0;
            lpc_bits_acc   <= 32'd0;
            ld_msb         <= 6'd0;
            ld_e           <= 32'sd1;
            ld_best_e      <= 32'sd1;
            ld_best_ord    <= 4'd0;
            ld_m           <= 4'd1;
            ld_j           <= 4'd0;
            ld_acc         <= 64'sd0;
            ld_k           <= 32'sd0;
            ld_mul_a       <= 32'sd0;
            ld_mul_b       <= 32'sd0;
            div_neg        <= 1'b0;
            div_rem        <= 64'd0;
            div_shifted_den<= 64'd0;
            div_q          <= 25'd0;
            div_bit        <= 5'd0;
            q_max_a        <= 32'd0;
            q_abs_a        <= 32'd0;
            q_max_qlp      <= 32'd2046;
            norm_val       <= 48'sd0;
            norm_cnt       <= 6'd0;
            norm_rsh       <= 1'b0;
            ld_e_thresh    <= 32'sd0;
            q_test_a       <= 32'd0;
            q_cur_a        <= 32'sd0;
            q_sh_cnt       <= 5'd0;

            for (int k = 0; k < 3; k = k + 1) fir_s_pipe[k] <= 17'sd0;
            for (int k = 0; k < 12; k = k + 1) begin
                lpc_cur_coeff[k] <= 12'sd0;
                lpc_hist[k]      <= 17'sd0;
                ld_a[k+1]        <= 32'sd0;
                ld_tmp[k+1]      <= 32'sd0;
                ld_best_a[k+1]   <= 32'sd0;
            end
            for (int k = 0; k < 13; k = k + 1) begin
                xw_d[k]     <= 18'sd0;
                ac_r[k]     <= 48'sd0;
                ld_rnorm[k] <= 32'sd0;
            end
            for (int m = 0; m < 8; m = m + 1) begin
                lpc_part_sum[m] <= 32'd0;
                lpc_part_max[m] <= 22'd0;
                lpc_k[m]        <= 5'd0;
            end

            for (int c = 0; c < 4; c = c + 1) begin
                p1_first[c]    <= 17'sd0;
                p1_best_ord[c] <= 3'd0;
                p1_best_sum[c] <= 34'd0;
                for (int h = 0; h < 4; h = h + 1) p1_hist[c][h] <= 17'sd0;
                for (int o = 0; o < 5; o = o + 1) begin
                    p1_zu_r[c][o] <= 22'd0;
                    p1_sum[c][o]  <= 34'd0;
                end
            end
            for (int sf = 0; sf < 2; sf = sf + 1) begin
                win_ch[sf]        <= 2'd0;
                win_ord[sf]       <= 3'd0;
                win_mode[sf]      <= 2'd0;
                win_const_val[sf] <= 17'sd0;
                win_bps[sf]       <= 5'd16;
                lpc_win_ord[sf]   <= 4'd1;
                lpc_win_shift[sf] <= 4'd0;
                lpc_win_prec[sf]  <= 4'd12;
                for (int k = 0; k < 12; k = k + 1) lpc_win_coeff[sf][k] <= 12'sd0;
                p2_zu_r[sf]       <= 22'd0;
                p2_acc_sum[sf]    <= 32'd0;
                p2_acc_max[sf]    <= 22'd0;
                p2_bits_acc[sf]   <= 32'd0;
                for (int m = 0; m < 8; m = m + 1) begin
                    p2_part_sum[sf][m] <= 32'd0;
                    p2_part_max[sf][m] <= 22'd0;
                    p2_k[sf][m]        <= 5'd0;
                end
            end
        end else begin
            out_wr_en  <= 1'b0;
            push_en    = 1'b0;
            push_nbits = 6'd0;
            push_val   = 32'd0;

            case (state)
                // -------------------------------------------------------------
                // IDLE: wait for start pulse
                // -------------------------------------------------------------
                S_IDLE: begin
                    if (start) begin
                        busy           <= 1'b1;
                        done           <= 1'b0;
                        frame_num_r    <= frame_num;
                        s_idx          <= 12'd0;
                        p_idx          <= 12'd0;
                        p_valid        <= 1'b0;
                        rd_sample_addr <= 12'd0;
                        p1_const       <= 4'hF;
                        for (int c = 0; c < 4; c = c + 1) begin
                            p1_first[c] <= 17'sd0;
                            for (int h = 0; h < 4; h = h + 1) p1_hist[c][h] <= 17'sd0;
                            for (int o = 0; o < 5; o = o + 1) p1_sum[c][o]  <= 34'd0;
                        end
                        state <= S_P1_PRE0;
                    end
                end

                // -------------------------------------------------------------
                // PASS 1: 2-cycle BRAM+decorr prefetch -> 2-stage pipelined scan
                // -------------------------------------------------------------
                S_P1_PRE0: begin
                    rd_sample_addr <= 12'd1;
                    state          <= S_P1_PRE1;
                end

                S_P1_PRE1: begin
                    rd_sample_addr <= 12'd2;
                    s_idx          <= 12'd0;
                    p_valid        <= 1'b0;
                    state          <= S_P1_SCAN;
                end

                S_P1_SCAN: begin
                    for (int c = 0; c < 4; c = c + 1) begin
                        if (s_idx == 12'd0) begin
                            p1_first[c] <= ch_s_r[c];
                        end else if (ch_s_r[c] != p1_first[c]) begin
                            p1_const[c] <= 1'b0;
                        end

                        for (int o = 0; o < 5; o = o + 1) begin
                            p1_zu_r[c][o] <= zigzag22(ch_res[c][o]);
                        end

                        p1_hist[c][3] <= p1_hist[c][2];
                        p1_hist[c][2] <= p1_hist[c][1];
                        p1_hist[c][1] <= p1_hist[c][0];
                        p1_hist[c][0] <= ch_s_r[c];
                    end

                    if (p_valid) begin
                        for (int c = 0; c < 4; c = c + 1) begin
                            for (int o = 0; o < 5; o = o + 1) begin
                                if (p_idx >= o[11:0]) begin
                                    p1_sum[c][o] <= p1_sum[c][o] + {12'd0, p1_zu_r[c][o]};
                                end
                            end
                        end
                    end

                    p_idx   <= s_idx;
                    p_valid <= 1'b1;

                    if (s_idx == 12'd2351) begin
                        state <= S_P1_FLUSH;
                    end else begin
                        s_idx          <= s_idx + 12'd1;
                        rd_sample_addr <= (s_idx < 12'd2349) ? (s_idx + 12'd3) : 12'd2351;
                    end
                end

                S_P1_FLUSH: begin
                    for (int c = 0; c < 4; c = c + 1) begin
                        for (int o = 0; o < 5; o = o + 1) begin
                            p1_sum[c][o] <= p1_sum[c][o] + {12'd0, p1_zu_r[c][o]};
                        end
                    end
                    dec_c <= 2'd0;
                    dec_o <= 3'd0;
                    state <= S_P1_DEC_ORD;
                end

                S_P1_DEC_ORD: begin
                    if (dec_o == 3'd0) begin
                        p1_best_ord[dec_c] <= 3'd0;
                        p1_best_sum[dec_c] <= p1_const[dec_c] ? 34'd0 : p1_sum[dec_c][0];
                    end else if (!p1_const[dec_c] && p1_sum[dec_c][dec_o] < p1_best_sum[dec_c]) begin
                        p1_best_ord[dec_c] <= dec_o;
                        p1_best_sum[dec_c] <= p1_sum[dec_c][dec_o];
                    end

                    if (dec_o == 3'd4) begin
                        dec_o <= 3'd0;
                        if (dec_c == 2'd3) begin
                            state <= S_P1_DEC_SUM;
                        end else begin
                            dec_c <= dec_c + 2'd1;
                        end
                    end else begin
                        dec_o <= dec_o + 3'd1;
                    end
                end

                S_P1_DEC_SUM: begin
                    cost_indep_r <= {1'b0, p1_best_sum[0]} + {1'b0, p1_best_sum[1]};
                    cost_ls_r    <= {1'b0, p1_best_sum[0]} + {1'b0, p1_best_sum[3]};
                    cost_rs_r    <= {1'b0, p1_best_sum[3]} + {1'b0, p1_best_sum[1]};
                    cost_ms_r    <= {1'b0, p1_best_sum[2]} + {1'b0, p1_best_sum[3]};
                    state        <= S_P1_DEC_WIN;
                end

                S_P1_DEC_WIN: begin
                    logic [3:0] b_assign;
                    logic [1:0] b_c0, b_c1;
                    b_assign = 4'd1; b_c0 = 2'd0; b_c1 = 2'd1;
                    if (cost_ms_r <= cost_indep_r && cost_ms_r <= cost_ls_r && cost_ms_r <= cost_rs_r) begin
                        b_assign = 4'd10; b_c0 = 2'd2; b_c1 = 2'd3;
                    end else if (cost_ls_r <= cost_indep_r && cost_ls_r <= cost_rs_r) begin
                        b_assign = 4'd8;  b_c0 = 2'd0; b_c1 = 2'd3;
                    end else if (cost_rs_r < cost_indep_r) begin
                        b_assign = 4'd9;  b_c0 = 2'd3; b_c1 = 2'd1;
                    end

                    chan_assign      <= b_assign;
                    win_ch[0]        <= b_c0;
                    win_ch[1]        <= b_c1;
                    win_ord[0]       <= p1_best_ord[b_c0];
                    win_ord[1]       <= p1_best_ord[b_c1];
                    win_const_val[0] <= p1_first[b_c0];
                    win_const_val[1] <= p1_first[b_c1];
                    win_mode[0]      <= p1_const[b_c0] ? 2'd0 : 2'd2;
                    win_mode[1]      <= p1_const[b_c1] ? 2'd0 : 2'd2;
                    win_bps[0]       <= (b_c0 == 2'd3) ? 5'd17 : 5'd16;
                    win_bps[1]       <= (b_c1 == 2'd3) ? 5'd17 : 5'd16;

                    for (int c = 0; c < 4; c = c + 1) begin
                        for (int h = 0; h < 4; h = h + 1) p1_hist[c][h] <= 17'sd0;
                    end
                    // Exact FIXED header + warm-up bits: 14 + ord * bps
                    p2_bits_acc[0] <= 32'd14 + ({29'd0, p1_best_ord[b_c0]} * ((b_c0 == 2'd3) ? 32'd17 : 32'd16));
                    p2_bits_acc[1] <= 32'd14 + ({29'd0, p1_best_ord[b_c1]} * ((b_c1 == 2'd3) ? 32'd17 : 32'd16));
                    for (int sf = 0; sf < 2; sf = sf + 1) begin
                        p2_acc_sum[sf]  <= 32'd0;
                        p2_acc_max[sf]  <= 22'd0;
                        for (int m = 0; m < 8; m = m + 1) begin
                            p2_part_sum[sf][m] <= 32'd0;
                            p2_part_max[sf][m] <= 22'd0;
                        end
                    end
                    p2_rice2       <= 2'b00;
                    rd_sample_addr <= 12'd0;
                    s_idx          <= 12'd0;
                    p_idx          <= 12'd0;
                    p_valid        <= 1'b0;
                    part_idx       <= 3'd0;
                    part_rem       <= 9'd293;
                    state          <= S_P2_PRE0;
                end

                // -------------------------------------------------------------
                // PASS 2: 2-stage pipelined per-partition sum & max (FIXED)
                // -------------------------------------------------------------
                S_P2_PRE0: begin
                    rd_sample_addr <= 12'd1;
                    state          <= S_P2_PRE1;
                end

                S_P2_PRE1: begin
                    rd_sample_addr <= 12'd2;
                    s_idx          <= 12'd0;
                    p_valid        <= 1'b0;
                    state          <= S_P2_SCAN;
                end

                S_P2_SCAN: begin
                    for (int sf = 0; sf < 2; sf = sf + 1) begin
                        if (win_mode[sf] == 2'd2 && s_idx >= {9'd0, win_ord[sf]}) begin
                            p2_zu_r[sf] <= zigzag22(pick_res(win_ch[sf], win_ord[sf]));
                        end else begin
                            p2_zu_r[sf] <= 22'd0;
                        end
                    end

                    for (int c = 0; c < 4; c = c + 1) begin
                        p1_hist[c][3] <= p1_hist[c][2];
                        p1_hist[c][2] <= p1_hist[c][1];
                        p1_hist[c][1] <= p1_hist[c][0];
                        p1_hist[c][0] <= ch_s_r[c];
                    end

                    if (p_valid) begin
                        for (int sf = 0; sf < 2; sf = sf + 1) begin
                            logic [31:0] ns;
                            logic [21:0] nm;
                            ns = p2_acc_sum[sf] + {10'd0, p2_zu_r[sf]};
                            nm = (p2_zu_r[sf] > p2_acc_max[sf]) ? p2_zu_r[sf] : p2_acc_max[sf];
                            if (part_rem == 9'd0) begin
                                p2_part_sum[sf][part_idx] <= ns;
                                p2_part_max[sf][part_idx] <= nm;
                                p2_acc_sum[sf]            <= 32'd0;
                                p2_acc_max[sf]            <= 22'd0;
                            end else begin
                                p2_acc_sum[sf] <= ns;
                                p2_acc_max[sf] <= nm;
                            end
                        end

                        if (part_rem == 9'd0) begin
                            part_rem <= 9'd293;
                            part_idx <= part_idx + 3'd1;
                        end else begin
                            part_rem <= part_rem - 9'd1;
                        end
                    end

                    p_idx   <= s_idx;
                    p_valid <= 1'b1;

                    if (s_idx == 12'd2351) begin
                        state <= S_P2_FLUSH;
                    end else begin
                        s_idx          <= s_idx + 12'd1;
                        rd_sample_addr <= (s_idx < 12'd2349) ? (s_idx + 12'd3) : 12'd2351;
                    end
                end

                S_P2_FLUSH: begin
                    for (int sf = 0; sf < 2; sf = sf + 1) begin
                        p2_part_sum[sf][part_idx] <= p2_acc_sum[sf] + {10'd0, p2_zu_r[sf]};
                        p2_part_max[sf][part_idx] <= (p2_zu_r[sf] > p2_acc_max[sf]) ? p2_zu_r[sf] : p2_acc_max[sf];
                    end
                    dec_sf <= 1'b0;
                    dec_m  <= 3'd0;
                    state  <= S_P2_DEC_MUX;
                end

                S_P2_DEC_MUX: begin
                    dec_sum_r <= p2_part_sum[dec_sf][dec_m];
                    dec_max_r <= p2_part_max[dec_sf][dec_m];
                    state     <= S_P2_DEC_K;
                end

                S_P2_DEC_K: begin
                    logic [4:0] kv;
                    kv = pick_rice_k(dec_sum_r, dec_max_r);
                    p2_k[dec_sf][dec_m] <= kv;
                    dec_k_r             <= kv;
                    if (kv >= 5'd15) begin
                        p2_rice2[dec_sf] <= 1'b1;
                    end
                    state <= S_P2_DEC_COST;
                end

                S_P2_DEC_COST: begin
                    logic [31:0] q_upper;
                    logic [31:0] rem_bits;
                    q_upper             = dec_sum_r >> dec_k_r;
                    rem_bits            = mul294_u6({1'b0, dec_k_r} + 6'd1);
                    p2_bits_acc[dec_sf] <= p2_bits_acc[dec_sf] + 32'd5 + q_upper + rem_bits;

                    if (dec_m == 3'd7) begin
                        dec_m <= 3'd0;
                        if (dec_sf == 1'b1) begin
                            state <= S_P2_DEC_FIN;
                        end else begin
                            dec_sf <= 1'b1;
                            state  <= S_P2_DEC_MUX;
                        end
                    end else begin
                        dec_m <= dec_m + 3'd1;
                        state <= S_P2_DEC_MUX;
                    end
                end

                S_P2_DEC_FIN: begin
                    for (int sf = 0; sf < 2; sf = sf + 1) begin
                        logic [31:0] verb_thresh;
                        verb_thresh = (win_bps[sf] == 5'd17) ? 32'd40000 : 32'd37640; // 8 + 2352*bps
                        if (win_mode[sf] == 2'd2 && p2_bits_acc[sf] >= verb_thresh) begin
                            win_mode[sf] <= 2'd1; // VERBATIM fallback
                        end
                    end
                    // Transition into DSP-Accelerated LPC-12 Evaluator (sf = 0, then sf = 1)
                    lpc_sf <= 1'b0;
                    state  <= S_LPC_START;
                end

                // =============================================================
                // PASS 2B (v1.9): DSP-Accelerated LPC-12 Evaluator
                // =============================================================
                S_LPC_START: begin
                    if (win_mode[lpc_sf] == 2'd0) begin
                        // Already CONSTANT (optimal) -> skip LPC
                        state <= S_LPC_NEXT_SF;
                    end else begin
                        lpc_ch         <= win_ch[lpc_sf];
                        rd_sample_addr <= 12'd0;
                        s_idx          <= 12'd0;
                        ac_v           <= 5'd0;
                        ac_flush_cnt   <= 3'd0;
                        for (int k = 0; k < 13; k = k + 1) begin
                            xw_d[k] <= 18'sd0;
                            ac_r[k] <= 48'sd0;
                        end
                        state <= S_LPC_AC_PRE0;
                    end
                end

                S_LPC_AC_PRE0: begin
                    rd_sample_addr <= 12'd1;
                    state          <= S_LPC_AC_PRE1;
                end

                S_LPC_AC_PRE1: begin
                    rd_sample_addr <= 12'd2;
                    s_idx          <= 12'd0;
                    ac_v           <= 5'd0;
                    state          <= S_LPC_AC_SCAN;
                end

                // 6-stage fully pipelined Welch window + 13-lag DSP autocorrelation
                S_LPC_AC_SCAN: begin
                    // Stage 0: center-offset d = s_idx - 1176 & sample capture
                    w_d_r <= $signed({1'b0, s_idx}) - 13'sd1176;
                    ac_s0 <= ch_s_r[lpc_ch];
                    // Stage 1: d^2 (DSP 1)
                    w_d2_r <= ($signed(w_d_r) * $signed(w_d_r));
                    ac_s1  <= ac_s0;
                    // Stage 2: d^2 * 24843 (DSP 2) -> [35:20] = 0..32766
                    w_scaled_r <= w_d2_r * 24'd24843;
                    ac_s2      <= ac_s1;
                    // Stage 3: x_w = (s * w_val) >>> 15 (DSP 3) -> shift delay line
                    if (ac_v[2]) begin
                        for (int k = 12; k >= 1; k = k - 1) xw_d[k] <= xw_d[k-1];
                        xw_d[0] <= w_prod_w[32:15];
                    end
                    // Stage 4: mul_p[0..12] <= xw_d[0] * xw_d[k] (always_ff above)
                    // Stage 5: accumulate R[0..12]
                    if (ac_v[4]) begin
                        for (int k = 0; k < 13; k = k + 1) begin
                            ac_r[k] <= ac_r[k] + {{12{mul_p[k][35]}}, mul_p[k]};
                        end
                    end

                    ac_v <= {ac_v[3:0], 1'b1};
                    if (s_idx == 12'd2351) begin
                        ac_flush_cnt <= 3'd0;
                        state        <= S_LPC_AC_FLUSH;
                    end else begin
                        s_idx          <= s_idx + 12'd1;
                        rd_sample_addr <= (s_idx < 12'd2349) ? (s_idx + 12'd3) : 12'd2351;
                    end
                end

                // Drain final 5 samples through the Welch + MAC pipeline
                S_LPC_AC_FLUSH: begin
                    w_d2_r     <= ($signed(w_d_r) * $signed(w_d_r));
                    ac_s1      <= ac_s0;
                    w_scaled_r <= w_d2_r * 24'd24843;
                    ac_s2      <= ac_s1;
                    if (ac_v[2]) begin
                        for (int k = 12; k >= 1; k = k - 1) xw_d[k] <= xw_d[k-1];
                        xw_d[0] <= w_prod_w[32:15];
                    end
                    if (ac_v[4]) begin
                        for (int k = 0; k < 13; k = k + 1) begin
                            ac_r[k] <= ac_r[k] + {{12{mul_p[k][35]}}, mul_p[k]};
                        end
                    end
                    ac_v <= {ac_v[3:0], 1'b0};
                    if (ac_flush_cnt == 3'd4) begin
                        state <= S_LPC_NORM_INIT;
                    end else begin
                        ac_flush_cnt <= ac_flush_cnt + 3'd1;
                    end
                end

                // Normalize R[0..12] into Q28..Q29 signed 32-bit (bit-serial shift: 0 barrel shifters)
                S_LPC_NORM_INIT: begin
                    if (ac_r[0] <= 48'sd256) begin
                        state <= S_LPC_NEXT_SF;
                    end else begin
                        ld_msb <= floor_log2_47(ac_r[0][46:0]);
                        ld_j   <= 4'd0;
                        state  <= S_LPC_NORM_RD;
                    end
                end

                S_LPC_NORM_RD: begin
                    norm_val <= ac_r[ld_j];
                    if (ld_msb > 6'd28) begin
                        norm_rsh <= 1'b1;
                        norm_cnt <= ld_msb - 6'd28;
                    end else begin
                        norm_rsh <= 1'b0;
                        norm_cnt <= 6'd28 - ld_msb;
                    end
                    state <= S_LPC_NORM_SH;
                end

                S_LPC_NORM_SH: begin
                    if (norm_cnt == 6'd0) begin
                        state <= S_LPC_NORM_ST;
                    end else begin
                        norm_val <= norm_rsh ? (norm_val >>> 1) : (norm_val <<< 1);
                        norm_cnt <= norm_cnt - 6'd1;
                    end
                end

                S_LPC_NORM_ST: begin
                    if (ld_j == 4'd0) begin
                        // Add tiny 2^-18 ridge regularization for strict positive-definiteness
                        logic signed [31:0] r0_reg;
                        r0_reg      = norm_val[31:0] + (norm_val[31:0] >>> 18) + 32'sd1;
                        ld_rnorm[0] <= r0_reg;
                        ld_e        <= r0_reg;
                        ld_best_e   <= r0_reg;
                    end else begin
                        ld_rnorm[ld_j]  <= norm_val[31:0];
                        ld_a[ld_j]      <= 32'sd0;
                        ld_tmp[ld_j]    <= 32'sd0;
                        ld_best_a[ld_j] <= 32'sd0;
                    end

                    if (ld_j == 4'd12) begin
                        ld_best_ord <= 4'd0;
                        ld_m        <= 4'd1;
                        state       <= S_LPC_LD_INIT_M;
                    end else begin
                        ld_j  <= ld_j + 4'd1;
                        state <= S_LPC_NORM_RD;
                    end
                end

                // Levinson-Durbin Order m (1..12): num = R[m] - sum_{j=1..m-1} a[j]*R[m-j]
                S_LPC_LD_INIT_M: begin
                    ld_acc <= {{8{ld_rnorm[ld_m][31]}}, ld_rnorm[ld_m], 24'd0};
                    ld_j   <= 4'd1;
                    if (ld_m == 4'd1) begin
                        state <= S_LPC_LD_DIV_PREP;
                    end else begin
                        ld_mul_a <= ld_a[1];
                        ld_mul_b <= ld_rnorm[ld_m - 4'd1];
                        state    <= S_LPC_LD_DOT_M;
                    end
                end

                S_LPC_LD_DOT_M: begin
                    state <= S_LPC_LD_DOT_M2;
                end

                S_LPC_LD_DOT_M2: begin
                    state <= S_LPC_LD_DOT_A;
                end

                S_LPC_LD_DOT_A: begin
                    ld_acc <= ld_acc - ld_mul_p2;
                    if (ld_j + 4'd1 == ld_m) begin
                        state <= S_LPC_LD_DIV_PREP;
                    end else begin
                        ld_j     <= ld_j + 4'd1;
                        ld_mul_a <= ld_a[ld_j + 4'd1];
                        ld_mul_b <= ld_rnorm[ld_m - ld_j - 4'd1];
                        state    <= S_LPC_LD_DOT_M;
                    end
                end

                // Serial 25-cycle restoring divider: k_m = ld_acc / ld_e (Q24)
                S_LPC_LD_DIV_PREP: begin
                    div_neg         <= ld_acc[63];
                    div_rem         <= ld_acc[63] ? -ld_acc : ld_acc;
                    div_shifted_den <= {8'd0, ld_e, 24'd0};
                    div_q           <= 25'd0;
                    div_bit         <= 5'd24;
                    state           <= S_LPC_LD_DIV;
                end

                S_LPC_LD_DIV: begin
                    if (div_rem >= div_shifted_den) begin
                        div_rem <= div_rem - div_shifted_den;
                        div_q   <= {div_q[23:0], 1'b1};
                    end else begin
                        div_q   <= {div_q[23:0], 1'b0};
                    end
                    div_shifted_den <= {1'b0, div_shifted_den[63:1]};
                    if (div_bit == 5'd0) begin
                        state <= S_LPC_LD_DIV_END;
                    end else begin
                        div_bit <= div_bit - 5'd1;
                    end
                end

                S_LPC_LD_DIV_END: begin
                    logic [24:0]        q_clamp;
                    logic signed [31:0] k_val;
                    q_clamp       = (div_q >= 25'd16711680) ? 25'd16711680 : div_q; // <= 0.996 * 2^24
                    k_val         = div_neg ? -$signed({7'd0, q_clamp}) : $signed({7'd0, q_clamp});
                    ld_k          <= k_val;
                    ld_tmp[ld_m]  <= k_val;
                    ld_j          <= 4'd1;
                    if (ld_m == 4'd1) begin
                        state <= S_LPC_LD_ERR1;
                    end else begin
                        ld_mul_a <= k_val;
                        ld_mul_b <= ld_a[ld_m - 4'd1];
                        state    <= S_LPC_LD_UPD_M;
                    end
                end

                S_LPC_LD_UPD_M: begin
                    state <= S_LPC_LD_UPD_M2;
                end

                S_LPC_LD_UPD_M2: begin
                    state <= S_LPC_LD_UPD_A;
                end

                S_LPC_LD_UPD_A: begin
                    ld_tmp[ld_j] <= ld_a[ld_j] - ld_mul_p2[55:24];
                    if (ld_j + 4'd1 == ld_m) begin
                        state <= S_LPC_LD_ERR1;
                    end else begin
                        ld_j     <= ld_j + 4'd1;
                        ld_mul_a <= ld_k;
                        ld_mul_b <= ld_a[ld_m - ld_j - 4'd1];
                        state    <= S_LPC_LD_UPD_M;
                    end
                end

                // Update error E = E * (1 - k^2) & sequentially commit ld_tmp -> ld_a
                S_LPC_LD_ERR1: begin
                    ld_mul_a <= ld_k;
                    ld_mul_b <= ld_k;
                    ld_j     <= 4'd1;
                    state    <= S_LPC_LD_CPY_A;
                end

                S_LPC_LD_CPY_A: begin
                    ld_a[ld_j] <= ld_tmp[ld_j];
                    if (ld_j == ld_m) begin
                        state <= S_LPC_LD_ERR2W;
                    end else begin
                        ld_j <= ld_j + 4'd1;
                    end
                end

                S_LPC_LD_ERR2W: begin
                    state <= S_LPC_LD_ERR3;
                end

                S_LPC_LD_ERR3: begin
                    ld_mul_a <= ld_mul_p2[55:24]; // k^2 in Q24
                    ld_mul_b <= ld_e;
                    state    <= S_LPC_LD_ERR3W;
                end

                S_LPC_LD_ERR3W: begin
                    state <= S_LPC_LD_ERR3W2;
                end

                S_LPC_LD_ERR3W2: begin
                    state <= S_LPC_LD_ERR4;
                end

                S_LPC_LD_ERR4: begin
                    logic signed [31:0] e_new;
                    logic signed [31:0] e_drop;
                    e_drop      = ld_mul_p2[55:24];
                    e_new       = (ld_e > e_drop + 32'sd1) ? (ld_e - e_drop) : 32'sd1;
                    ld_e        <= e_new;
                    ld_e_thresh <= ld_best_e - (ld_best_e >>> 6);
                    state       <= S_LPC_LD_ERR5;
                end

                S_LPC_LD_ERR5: begin
                    // AIC/MDL order criterion: accept higher order when error drops > 1.56%
                    if (ld_m == 4'd1 || (ld_e < ld_e_thresh)) begin
                        ld_best_e   <= ld_e;
                        ld_best_ord <= ld_m;
                        ld_j        <= 4'd1;
                        state       <= S_LPC_LD_CPY_BEST;
                    end else begin
                        state <= S_LPC_LD_NEXT_M;
                    end
                end

                S_LPC_LD_CPY_BEST: begin
                    ld_best_a[ld_j] <= (ld_j <= ld_m) ? ld_a[ld_j] : 32'sd0;
                    if (ld_j == 4'd12) begin
                        state <= S_LPC_LD_NEXT_M;
                    end else begin
                        ld_j <= ld_j + 4'd1;
                    end
                end

                S_LPC_LD_NEXT_M: begin
                    if (ld_m == 4'd12 || ld_e <= 32'sd256) begin
                        ld_j           <= 4'd1;
                        q_max_a        <= 32'd0;
                        lpc_cur_prec   <= (win_bps[lpc_sf] == 5'd17) ? 4'd11 : 4'd12;
                        q_max_qlp      <= (win_bps[lpc_sf] == 5'd17) ? 32'd1022 : 32'd2046;
                        lpc_cur_shift  <= 4'd15;
                        state          <= S_LPC_QUANT_MAX_RD;
                    end else begin
                        ld_m  <= ld_m + 4'd1;
                        state <= S_LPC_LD_INIT_M;
                    end
                end

                // Quantize ld_best_a[1..ld_best_ord] to RFC 9639 11/12-bit signed + shift 0..15
                // (3-stage pipelined RD -> ABS -> CMP for >150 MHz timing closure)
                S_LPC_QUANT_MAX_RD: begin
                    if (ld_best_ord == 4'd0) begin
                        state <= S_LPC_NEXT_SF;
                    end else begin
                        q_cur_a <= ld_best_a[ld_j];
                        state   <= S_LPC_QUANT_MAX_ABS;
                    end
                end

                S_LPC_QUANT_MAX_ABS: begin
                    q_abs_a <= q_cur_a[31] ? (-q_cur_a) : q_cur_a;
                    state   <= S_LPC_QUANT_MAX_CMP;
                end

                S_LPC_QUANT_MAX_CMP: begin
                    if (q_abs_a > q_max_a) q_max_a <= q_abs_a;
                    if (ld_j == ld_best_ord) begin
                        lpc_cur_ord <= ld_best_ord;
                        state       <= S_LPC_QUANT_SH_INIT;
                    end else begin
                        ld_j  <= ld_j + 4'd1;
                        state <= S_LPC_QUANT_MAX_RD;
                    end
                end

                S_LPC_QUANT_SH_INIT: begin
                    // Initial shift is 15 -> right-shift by 24 - 15 = 9 (constant!)
                    q_test_a <= {9'd0, q_max_a[31:9]};
                    state    <= S_LPC_QUANT_SH;
                end

                S_LPC_QUANT_SH: begin
                    if (q_max_a == 32'd0 || {24'd0, q_max_a[31:24]} >= q_max_qlp) begin
                        state <= S_LPC_NEXT_SF;
                    end else if (lpc_cur_shift > 4'd0 && (q_test_a > q_max_qlp)) begin
                        lpc_cur_shift <= lpc_cur_shift - 4'd1;
                        q_test_a      <= {1'b0, q_test_a[31:1]};
                    end else begin
                        ld_j  <= 4'd1;
                        state <= S_LPC_QUANT_RD;
                    end
                end

                S_LPC_QUANT_RD: begin
                    q_cur_a  <= ld_best_a[ld_j];
                    q_sh_cnt <= 5'd24 - {1'b0, lpc_cur_shift}; // 9..24
                    state    <= S_LPC_QUANT_SHIFT;
                end

                S_LPC_QUANT_SHIFT: begin
                    if (q_sh_cnt == 5'd1) begin
                        q_cur_a <= (q_cur_a + 32'sd1) >>> 1;
                        state   <= S_LPC_QUANT_ST;
                    end else begin
                        q_cur_a  <= q_cur_a >>> 1;
                        q_sh_cnt <= q_sh_cnt - 5'd1;
                    end
                end

                S_LPC_QUANT_ST: begin
                    logic signed [31:0] lim_pos, lim_neg;
                    lim_pos = $signed(q_max_qlp);
                    lim_neg = -$signed(q_max_qlp);
                    if (ld_j <= lpc_cur_ord) begin
                        if (q_cur_a > lim_pos)      lpc_cur_coeff[ld_j - 4'd1] <= lim_pos[11:0];
                        else if (q_cur_a < lim_neg) lpc_cur_coeff[ld_j - 4'd1] <= lim_neg[11:0];
                        else                        lpc_cur_coeff[ld_j - 4'd1] <= q_cur_a[11:0];
                    end else begin
                        lpc_cur_coeff[ld_j - 4'd1] <= 12'sd0;
                    end

                    if (ld_j == 4'd12) begin
                        // Prepare 12-tap DSP FIR Pass-2 Residual & Rice-8 Cost Scan
                        for (int k = 0; k < 12; k = k + 1) lpc_hist[k] <= 17'sd0;
                        for (int m = 0; m < 8; m = m + 1) begin
                            lpc_part_sum[m] <= 32'd0;
                            lpc_part_max[m] <= 22'd0;
                        end
                        lpc_acc_sum    <= 32'd0;
                        lpc_acc_max    <= 22'd0;
                        lpc_rice2      <= 1'b0;
                        lpc_ovf        <= 1'b0;
                        // Exact LPC header + warm-up + QLP coeffs bits:
                        // 8 (sf hdr) + ord*bps + 4 (prec) + 5 (shift) + ord*prec + 6 (rice hdr) = 23 + ord*(bps+prec)
                        lpc_bits_acc   <= 32'd23 + ({28'd0, lpc_cur_ord} * ({27'd0, win_bps[lpc_sf]} + {28'd0, lpc_cur_prec}));
                        rd_sample_addr <= 12'd0;
                        s_idx          <= 12'd0;
                        part_idx       <= 3'd0;
                        part_rem       <= 9'd293;
                        fir_v_pipe     <= 3'd0;
                        fir_a_pipe     <= 3'd0;
                        lpc_zu_valid   <= 1'b0;
                        lpc_zu_r       <= 22'd0;
                        state          <= S_LPC_FIR_PRE0;
                    end else begin
                        ld_j  <= ld_j + 4'd1;
                        state <= S_LPC_QUANT_RD;
                    end
                end

                // 12-tap Pipelined DSP FIR Scan across all 2,352 samples
                S_LPC_FIR_PRE0: begin
                    rd_sample_addr <= 12'd1;
                    state          <= S_LPC_FIR_PRE1;
                end

                S_LPC_FIR_PRE1: begin
                    rd_sample_addr <= 12'd2;
                    s_idx          <= 12'd0;
                    state          <= S_LPC_FIR_SCAN;
                end

                S_LPC_FIR_SCAN: begin
                    // Stage 0 -> mul_p runs on current lpc_hist; shift in new sample
                    for (int k = 11; k >= 1; k = k - 1) lpc_hist[k] <= lpc_hist[k-1];
                    lpc_hist[0]   <= ch_s_r[lpc_ch];
                    fir_s_pipe[0] <= ch_s_r[lpc_ch];
                    fir_s_pipe[1] <= fir_s_pipe[0];
                    fir_s_pipe[2] <= fir_s_pipe[1];
                    fir_v_pipe    <= {fir_v_pipe[1:0], (s_idx >= {8'd0, lpc_cur_ord})};
                    fir_a_pipe    <= {fir_a_pipe[1:0], 1'b1};

                    // Stage 3: fir_res_w ready for fir_s_pipe[2] -> register zigzag22
                    if (fir_a_pipe[2]) begin
                        lpc_zu_valid <= 1'b1;
                        if (fir_v_pipe[2]) begin
                            if (fir_res_w > 34'sd2097151 || fir_res_w < -34'sd2097152) begin
                                lpc_ovf  <= 1'b1;
                                lpc_zu_r <= 22'h3FFFFF;
                            end else begin
                                lpc_zu_r <= zigzag22(fir_res_w[21:0]);
                            end
                        end else begin
                            lpc_zu_r <= 22'd0;
                        end
                    end else begin
                        lpc_zu_valid <= 1'b0;
                    end

                    // Stage 4: accumulate into 8 x 294-sample partitions
                    if (lpc_zu_valid) begin
                        logic [31:0] ns;
                        logic [21:0] nm;
                        ns = lpc_acc_sum + {10'd0, lpc_zu_r};
                        nm = (lpc_zu_r > lpc_acc_max) ? lpc_zu_r : lpc_acc_max;
                        if (part_rem == 9'd0) begin
                            lpc_part_sum[part_idx] <= ns;
                            lpc_part_max[part_idx] <= nm;
                            lpc_acc_sum            <= 32'd0;
                            lpc_acc_max            <= 22'd0;
                            part_rem               <= 9'd293;
                            part_idx               <= part_idx + 3'd1;
                        end else begin
                            lpc_acc_sum <= ns;
                            lpc_acc_max <= nm;
                            part_rem    <= part_rem - 9'd1;
                        end
                    end

                    if (s_idx == 12'd2351) begin
                        fir_flush_cnt <= 3'd0;
                        state         <= S_LPC_FIR_FLUSH;
                    end else begin
                        s_idx          <= s_idx + 12'd1;
                        rd_sample_addr <= (s_idx < 12'd2349) ? (s_idx + 12'd3) : 12'd2351;
                    end
                end

                // Drain last 4 samples through the FIR pipeline into partition 7
                S_LPC_FIR_FLUSH: begin
                    fir_s_pipe[1] <= fir_s_pipe[0];
                    fir_s_pipe[2] <= fir_s_pipe[1];
                    fir_v_pipe    <= {fir_v_pipe[1:0], 1'b0};
                    fir_a_pipe    <= {fir_a_pipe[1:0], 1'b0};

                    if (fir_a_pipe[2]) begin
                        lpc_zu_valid <= 1'b1;
                        if (fir_v_pipe[2]) begin
                            if (fir_res_w > 34'sd2097151 || fir_res_w < -34'sd2097152) begin
                                lpc_ovf  <= 1'b1;
                                lpc_zu_r <= 22'h3FFFFF;
                            end else begin
                                lpc_zu_r <= zigzag22(fir_res_w[21:0]);
                            end
                        end else begin
                            lpc_zu_r <= 22'd0;
                        end
                    end else begin
                        lpc_zu_valid <= 1'b0;
                    end

                    if (lpc_zu_valid) begin
                        logic [31:0] ns;
                        logic [21:0] nm;
                        ns = lpc_acc_sum + {10'd0, lpc_zu_r};
                        nm = (lpc_zu_r > lpc_acc_max) ? lpc_zu_r : lpc_acc_max;
                        if (part_rem == 9'd0) begin
                            lpc_part_sum[part_idx] <= ns;
                            lpc_part_max[part_idx] <= nm;
                            lpc_acc_sum            <= 32'd0;
                            lpc_acc_max            <= 22'd0;
                            part_rem               <= 9'd293;
                            part_idx               <= part_idx + 3'd1;
                        end else begin
                            lpc_acc_sum <= ns;
                            lpc_acc_max <= nm;
                            part_rem    <= part_rem - 9'd1;
                        end
                    end

                    if (fir_flush_cnt == 3'd3) begin
                        dec_m <= 3'd0;
                        state <= S_LPC_DEC_MUX;
                    end else begin
                        fir_flush_cnt <= fir_flush_cnt + 3'd1;
                    end
                end

                // Exact 8-partition Rice-8 bit-cost estimator for LPC candidate
                S_LPC_DEC_MUX: begin
                    dec_sum_r <= lpc_part_sum[dec_m];
                    dec_max_r <= lpc_part_max[dec_m];
                    state     <= S_LPC_DEC_K;
                end

                S_LPC_DEC_K: begin
                    logic [4:0] kv;
                    kv = pick_rice_k(dec_sum_r, dec_max_r);
                    lpc_k[dec_m] <= kv;
                    dec_k_r      <= kv;
                    if (kv >= 5'd15) lpc_rice2 <= 1'b1;
                    state <= S_LPC_DEC_COST;
                end

                S_LPC_DEC_COST: begin
                    logic [31:0] q_upper;
                    logic [31:0] rem_bits;
                    q_upper      = dec_sum_r >> dec_k_r;
                    rem_bits     = mul294_u6({1'b0, dec_k_r} + 6'd1);
                    lpc_bits_acc <= lpc_bits_acc + 32'd5 + q_upper + rem_bits;

                    if (dec_m == 3'd7) begin
                        state <= S_LPC_DEC_FIN;
                    end else begin
                        dec_m <= dec_m + 3'd1;
                        state <= S_LPC_DEC_MUX;
                    end
                end

                // Commit LPC ONLY if strictly smaller than both FIXED and VERBATIM!
                S_LPC_DEC_FIN: begin
                    if (!lpc_ovf && (lpc_bits_acc < p2_bits_acc[lpc_sf]) && (lpc_bits_acc < lpc_verb_th)) begin
                        win_mode[lpc_sf]      <= 2'd3; // LPC wins!
                        lpc_win_ord[lpc_sf]   <= lpc_cur_ord;
                        lpc_win_shift[lpc_sf] <= lpc_cur_shift;
                        lpc_win_prec[lpc_sf]  <= lpc_cur_prec;
                        for (int k = 0; k < 12; k = k + 1) begin
                            lpc_win_coeff[lpc_sf][k] <= lpc_cur_coeff[k];
                        end
                        for (int m = 0; m < 8; m = m + 1) begin
                            p2_k[lpc_sf][m] <= lpc_k[m];
                        end
                        p2_rice2[lpc_sf] <= lpc_rice2;
                    end
                    state <= S_LPC_NEXT_SF;
                end

                S_LPC_NEXT_SF: begin
                    if (lpc_sf == 1'b0) begin
                        lpc_sf <= 1'b1;
                        state  <= S_LPC_START;
                    end else begin
                        bit_buf   <= 64'd0;
                        bit_cnt   <= 7'd0;
                        byte_ptr  <= 14'd0;
                        hdr_crc8  <= 8'd0;
                        frm_crc16 <= 16'd0;
                        hdr_step  <= 4'd0;
                        cur_sf    <= 1'b0;
                        state     <= S_HDR_EMIT;
                    end
                end

                // -------------------------------------------------------------
                // PASS 3A: Emit 8-byte FLAC Frame Header directly to out_ram
                // -------------------------------------------------------------
                S_HDR_EMIT: begin
                    logic [7:0] hb;
                    case (hdr_step)
                        4'd0:    hb = 8'hFF;
                        4'd1:    hb = 8'hF8;
                        4'd2:    hb = 8'h79; // 16-bit blocksize follows, 44.1 kHz
                        4'd3:    hb = {chan_assign, 4'b1000}; // 16-bit PCM
                        4'd4:    hb = frame_num_r;
                        4'd5:    hb = 8'h09; // (2352 - 1) >> 8 = 0x09
                        4'd6:    hb = 8'h2F; // (2352 - 1) & 0xFF = 0x2F
                        default: hb = hdr_crc8;
                    endcase

                    out_wr_en   <= 1'b1;
                    out_wr_addr <= byte_ptr;
                    out_wr_data <= hb;
                    byte_ptr    <= byte_ptr + 14'd1;
                    frm_crc16   <= crc16_byte(frm_crc16, hb);
                    if (hdr_step < 4'd7) begin
                        hdr_crc8 <= crc8_byte(hdr_crc8, hb);
                        hdr_step <= hdr_step + 4'd1;
                    end else begin
                        state <= S_SUB_HDR;
                    end
                end

                // -------------------------------------------------------------
                // PASS 3B: Emit Subframe Header & Dispatch (CONST/VERB/FIXED/LPC)
                // -------------------------------------------------------------
                S_SUB_HDR: begin
                    if (bit_flush_ready) begin
                        logic [5:0] sf_type;
                        cur_ch        <= win_ch[cur_sf];
                        cur_mode      <= win_mode[cur_sf];
                        cur_ord       <= (win_mode[cur_sf] == 2'd3) ? lpc_win_ord[cur_sf] : {1'b0, win_ord[cur_sf]};
                        cur_bps       <= win_bps[cur_sf];
                        lpc_cur_ord   <= lpc_win_ord[cur_sf];
                        lpc_cur_shift <= lpc_win_shift[cur_sf];
                        lpc_cur_prec  <= lpc_win_prec[cur_sf];
                        for (int k = 0; k < 12; k = k + 1) begin
                            lpc_cur_coeff[k] <= lpc_win_coeff[cur_sf][k];
                            lpc_hist[k]      <= 17'sd0;
                        end

                        if (win_mode[cur_sf] == 2'd0)      sf_type = 6'b000000;
                        else if (win_mode[cur_sf] == 2'd1) sf_type = 6'b000001;
                        else if (win_mode[cur_sf] == 2'd2) sf_type = {3'b001, win_ord[cur_sf]};
                        else                               sf_type = {2'b10, (lpc_win_ord[cur_sf] - 4'd1)};

                        push_en    = 1'b1;
                        push_nbits = 6'd8;
                        push_val   = {24'd0, 1'b0, sf_type, 1'b0};

                        for (int c = 0; c < 4; c = c + 1) begin
                            for (int h = 0; h < 4; h = h + 1) p1_hist[c][h] <= 17'sd0;
                        end
                        rd_sample_addr <= 12'd0;
                        s_idx          <= 12'd0;

                        if (win_mode[cur_sf] == 2'd0)      state <= S_SUB_CONST;
                        else if (win_mode[cur_sf] == 2'd1) state <= S_SUB_VERB_PRE0;
                        else                               state <= S_SUB_FIXED_WARM_PRE0;
                    end
                end

                S_SUB_CONST: begin
                    if (bit_flush_ready) begin
                        push_en    = 1'b1;
                        push_nbits = {1'b0, cur_bps};
                        push_val   = (cur_bps == 5'd17) ? {15'd0, win_const_val[cur_sf]}
                                                        : {16'd0, win_const_val[cur_sf][15:0]};
                        state      <= S_SUB_NEXT;
                    end
                end

                // VERBATIM subframe
                S_SUB_VERB_PRE0: state <= S_SUB_VERB_PRE1;
                S_SUB_VERB_PRE1: state <= S_SUB_VERB_LOOP;

                S_SUB_VERB_LOOP: begin
                    if (bit_flush_ready) begin
                        logic signed [16:0] sv;
                        sv         = ch_s_r[cur_ch];
                        push_en    = 1'b1;
                        push_nbits = {1'b0, cur_bps};
                        push_val   = (cur_bps == 5'd17) ? {15'd0, sv} : {16'd0, sv[15:0]};

                        if (s_idx == 12'd2351) begin
                            state <= S_SUB_NEXT;
                        end else begin
                            s_idx          <= s_idx + 12'd1;
                            rd_sample_addr <= s_idx + 12'd1;
                            state          <= S_SUB_VERB_PRE0;
                        end
                    end
                end

                // Warm-up samples (0..cur_ord-1) shared by FIXED & LPC subframes
                S_SUB_FIXED_WARM_PRE0: begin
                    if (cur_ord == 4'd0) begin
                        state <= S_SUB_FIXED_RICE_HDR;
                    end else begin
                        state <= S_SUB_FIXED_WARM_PRE1;
                    end
                end

                S_SUB_FIXED_WARM_PRE1: begin
                    state <= S_SUB_FIXED_WARM;
                end

                S_SUB_FIXED_WARM: begin
                    if (bit_flush_ready) begin
                        logic signed [16:0] sv;
                        sv         = ch_s_r[cur_ch];
                        push_en    = 1'b1;
                        push_nbits = {1'b0, cur_bps};
                        push_val   = (cur_bps == 5'd17) ? {15'd0, sv} : {16'd0, sv[15:0]};

                        p1_hist[cur_ch][3] <= p1_hist[cur_ch][2];
                        p1_hist[cur_ch][2] <= p1_hist[cur_ch][1];
                        p1_hist[cur_ch][1] <= p1_hist[cur_ch][0];
                        p1_hist[cur_ch][0] <= sv;
                        for (int k = 11; k >= 1; k = k - 1) lpc_hist[k] <= lpc_hist[k-1];
                        lpc_hist[0] <= sv;

                        if (s_idx + 12'd1 == {8'd0, cur_ord}) begin
                            s_idx          <= {8'd0, cur_ord};
                            rd_sample_addr <= {8'd0, cur_ord};
                            state          <= (cur_mode == 2'd3) ? S_SUB_LPC_HDR : S_SUB_FIXED_RICE_HDR;
                        end else begin
                            s_idx          <= s_idx + 12'd1;
                            rd_sample_addr <= s_idx + 12'd1;
                            state          <= S_SUB_FIXED_WARM_PRE0;
                        end
                    end
                end

                // LPC Subframe QLP Header: 4-bit (prec-1) + 5-bit signed shift (always >= 0)
                S_SUB_LPC_HDR: begin
                    if (bit_flush_ready) begin
                        push_en       = 1'b1;
                        push_nbits    = 6'd9;
                        push_val      = {23'd0, (lpc_cur_prec - 4'd1), 1'b0, lpc_cur_shift};
                        lpc_coeff_idx <= 4'd0;
                        state         <= S_SUB_LPC_COEFF;
                    end
                end

                // LPC Subframe QLP Coefficients (cur_ord x 11-bit or 12-bit signed)
                S_SUB_LPC_COEFF: begin
                    if (bit_flush_ready) begin
                        logic signed [11:0] cv;
                        cv         = lpc_cur_coeff[lpc_coeff_idx];
                        push_en    = 1'b1;
                        push_nbits = {2'd0, lpc_cur_prec};
                        push_val   = (lpc_cur_prec == 4'd12) ? {20'd0, cv} : {21'd0, cv[10:0]};
                        if (lpc_coeff_idx + 4'd1 == cur_ord) begin
                            state <= S_SUB_FIXED_RICE_HDR;
                        end else begin
                            lpc_coeff_idx <= lpc_coeff_idx + 4'd1;
                        end
                    end
                end

                // Emit 6-bit residual header: coding_method (0=RICE, 1=RICE2) + part_order (3)
                S_SUB_FIXED_RICE_HDR: begin
                    if (bit_flush_ready) begin
                        push_en        = 1'b1;
                        push_nbits     = 6'd6;
                        push_val       = {26'd0, 1'b0, p2_rice2[cur_sf], 4'd3};
                        part_idx       <= 3'd0;
                        part_rem       <= 9'd294 - {5'd0, cur_ord};
                        rd_sample_addr <= s_idx;
                        state          <= S_SUB_FIXED_PART_HDR;
                    end
                end

                // Emit partition Rice parameter (4 bits for RICE, 5 bits for RICE2)
                S_SUB_FIXED_PART_HDR: begin
                    if (bit_flush_ready) begin
                        cur_k      <= p2_k[cur_sf][part_idx];
                        push_en    = 1'b1;
                        push_nbits = p2_rice2[cur_sf] ? 6'd5 : 6'd4;
                        push_val   = {27'd0, p2_k[cur_sf][part_idx]};
                        state      <= S_SUB_FIXED_RES_PRE;
                    end
                end

                // Stage A of residual encode (FIXED: 1 cycle; LPC: launches 3-stage DSP FIR pipe)
                S_SUB_FIXED_RES_PRE: begin
                    logic signed [16:0] sv;
                    sv = ch_s_r[cur_ch];

                    if (s_idx < 12'd2351) begin
                        rd_sample_addr <= s_idx + 12'd1;
                    end

                    if (cur_mode == 2'd3) begin
                        // mul_p[0..11] latches lpc_hist * lpc_cur_coeff on this posedge!
                        lpc_emit_s <= sv;
                        for (int k = 11; k >= 1; k = k - 1) lpc_hist[k] <= lpc_hist[k-1];
                        lpc_hist[0] <= sv;
                        state       <= S_SUB_LPC_PIPE1;
                    end else begin
                        cur_u <= zigzag22(pick_res(cur_ch, cur_ord[2:0]));
                        p1_hist[cur_ch][3] <= p1_hist[cur_ch][2];
                        p1_hist[cur_ch][2] <= p1_hist[cur_ch][1];
                        p1_hist[cur_ch][1] <= p1_hist[cur_ch][0];
                        p1_hist[cur_ch][0] <= sv;
                        state              <= S_SUB_FIXED_RES_SHIFT;
                    end
                end

                S_SUB_LPC_PIPE1: state <= S_SUB_LPC_PIPE2;
                S_SUB_LPC_PIPE2: state <= S_SUB_LPC_PIPE3;

                S_SUB_LPC_PIPE3: begin
                    cur_u <= zigzag22(emit_res_w[21:0]);
                    state <= S_SUB_FIXED_RES_SHIFT;
                end

                // Stage B: compute quotient & masked remainder from registered cur_u & cur_k
                S_SUB_FIXED_RES_SHIFT: begin
                    cur_q   <= cur_u >> cur_k;
                    cur_rem <= cur_u & ((22'd1 << cur_k) - 22'd1);
                    state   <= S_SUB_FIXED_RES_Q;
                end

                // Emit unary quotient: cur_q zeros followed by a single '1' bit
                S_SUB_FIXED_RES_Q: begin
                    if (bit_flush_ready) begin
                        if (cur_q >= 22'd31) begin
                            push_en    = 1'b1;
                            push_nbits = 6'd31;
                            push_val   = 32'd0;
                            cur_q      <= cur_q - 22'd31;
                        end else begin
                            push_en    = 1'b1;
                            push_nbits = cur_q[5:0] + 6'd1;
                            push_val   = 32'd1;
                            if (cur_k == 5'd0) begin
                                if (s_idx == 12'd2351) begin
                                    state <= S_SUB_NEXT;
                                end else if (part_rem == 9'd1) begin
                                    s_idx    <= s_idx + 12'd1;
                                    part_idx <= part_idx + 3'd1;
                                    part_rem <= 9'd294;
                                    state    <= S_SUB_FIXED_PART_HDR;
                                end else begin
                                    s_idx    <= s_idx + 12'd1;
                                    part_rem <= part_rem - 9'd1;
                                    state    <= S_SUB_FIXED_RES_PRE;
                                end
                            end else begin
                                state <= S_SUB_FIXED_RES_REM;
                            end
                        end
                    end
                end

                // Emit cur_k remainder bits from pre-masked registered cur_rem
                S_SUB_FIXED_RES_REM: begin
                    if (bit_flush_ready) begin
                        push_en    = 1'b1;
                        push_nbits = {1'b0, cur_k};
                        push_val   = {10'd0, cur_rem};

                        if (s_idx == 12'd2351) begin
                            state <= S_SUB_NEXT;
                        end else if (part_rem == 9'd1) begin
                            s_idx    <= s_idx + 12'd1;
                            part_idx <= part_idx + 3'd1;
                            part_rem <= 9'd294;
                            state    <= S_SUB_FIXED_PART_HDR;
                        end else begin
                            s_idx    <= s_idx + 12'd1;
                            part_rem <= part_rem - 9'd1;
                            state    <= S_SUB_FIXED_RES_PRE;
                        end
                    end
                end

                S_SUB_NEXT: begin
                    if (cur_sf == 1'b0) begin
                        cur_sf <= 1'b1;
                        state  <= S_SUB_HDR;
                    end else begin
                        state <= S_ALIGN;
                    end
                end

                // Flush all remaining bytes from bit_buf and zero-pad final partial byte
                S_ALIGN: begin
                    if (bit_cnt == 7'd0) begin
                        state <= S_CRC_HI;
                    end else if (bit_cnt < 7'd8) begin
                        push_en    = 1'b1;
                        push_nbits = 6'd8 - bit_cnt[5:0];
                        push_val   = 32'd0;
                    end
                end

                S_CRC_HI: begin
                    out_wr_en   <= 1'b1;
                    out_wr_addr <= byte_ptr;
                    out_wr_data <= frm_crc16[15:8];
                    byte_ptr    <= byte_ptr + 14'd1;
                    state       <= S_CRC_LO;
                end

                S_CRC_LO: begin
                    out_wr_en   <= 1'b1;
                    out_wr_addr <= byte_ptr;
                    out_wr_data <= frm_crc16[7:0];
                    out_len     <= byte_ptr + 14'd1;
                    state       <= S_DONE;
                end

                S_DONE: begin
                    busy  <= 1'b0;
                    done  <= 1'b1;
                    state <= S_IDLE;
                end

                default: state <= S_IDLE;
            endcase

            // -----------------------------------------------------------------
            // Decoupled MSB-first Bitstream Accumulator & Registered Byte Flusher
            // -----------------------------------------------------------------
            if (state != S_IDLE && state != S_HDR_EMIT &&
                state != S_CRC_HI && state != S_CRC_LO && state != S_DONE) begin
                logic [63:0] base_buf;
                logic [6:0]  base_cnt;

                if (bit_cnt >= 7'd8) begin
                    logic [7:0] out_b;
                    out_b       = bit_buf[63:56];
                    out_wr_en   <= 1'b1;
                    out_wr_addr <= byte_ptr;
                    out_wr_data <= out_b;
                    byte_ptr    <= byte_ptr + 14'd1;
                    frm_crc16   <= crc16_byte(frm_crc16, out_b);
                    base_buf    = {bit_buf[55:0], 8'd0};
                    base_cnt    = bit_cnt - 7'd8;
                end else begin
                    base_buf    = bit_buf;
                    base_cnt    = bit_cnt;
                end

                if (push_en && push_nbits != 6'd0) begin
                    logic [63:0] shifted_val;
                    shifted_val = ({32'd0, push_val} << (7'd64 - base_cnt - {1'b0, push_nbits}));
                    bit_buf     <= base_buf | shifted_val;
                    bit_cnt     <= base_cnt + {1'b0, push_nbits};
                end else begin
                    bit_buf     <= base_buf;
                    bit_cnt     <= base_cnt;
                end
            end
        end
    end

endmodule
