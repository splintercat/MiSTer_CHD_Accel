// =============================================================================
// sdram_ctrl.sv — 100 MHz 16-bit SDR SDRAM Controller (32-bit Burst-2 R/W)
//
// Target: MiSTer FPGA / SuperStation One (Cyclone V SE, 32/64/128 MB SDRAM)
//
// Timing Design @ 100 MHz (T = 10.0 ns):
//   - SDRAM_CLK is driven 180 deg inverted from clk via altddio_out (datain_h=0,
//     datain_l=1), giving ~4.5 ns setup & ~4.5 ns hold on all commands/writes.
//   - CAS Latency = 3, Burst Length = 2 (one 32-bit word per transaction),
//     Auto-Precharge (A[10] = 1) on every read and write.
//   - SDRAM_DQ read data is captured on negedge clk (~4.1 ns setup, ~3.0 ns hold
//     dead center of the 100 MHz CAS-3 valid window) and registered into posedge clk.
//   - Auto-refresh issued every 750 cycles (7.5 us < 7.8125 us JEDEC spec).
//   - Hardware boot self-test writes & reads back two complementary 32-bit words
//     (0xA55A_5AA5 and 0x3C3C_C3C3) before asserting sdram_ok (protects bare
//     DE10-Nano boards without an SDRAM module installed!).
// =============================================================================
`timescale 1ns/1ps

module sdram_ctrl #(
    parameter logic [15:0] INIT_WAIT_CYCLES = 16'd20000 // 200 us @ 100 MHz (override small in sim)
)(
    input  logic        clk,
    input  logic        reset,

    // 32-bit Word Transaction Interface (32/64/128 MB SDRAM compatible: uses Col A[8:0] only!)
    //   addr[18:17] = Bank (0..3, one dedicated bank per Zstd lane)
    //   addr[16:8]  = Row[8:0] (512 rows x 256 32-bit words = 512 KiB/bank = 2 MiB total)
    //   addr[7:0]   = Col[8:1] (burst-2 -> 16-bit Col A[8:0] = {addr[7:0], 1'b0})
    input  logic        req,
    input  logic        we,
    input  logic [18:0] addr,
    input  logic [31:0] wdata,
    output logic        ack,
    output logic [31:0] rdata,

    // Hardware initialization & self-test status
    output logic        init_done,
    output logic        sdram_ok,

    // Physical 16-bit SDR SDRAM pins
    output logic        SDRAM_CLK,
    output logic        SDRAM_CKE,
    output logic [12:0] SDRAM_A,
    output logic [1:0]  SDRAM_BA,
    inout  wire  [15:0] SDRAM_DQ,
    output logic        SDRAM_DQML,
    output logic        SDRAM_DQMH,
    output logic        SDRAM_nCS,
    output logic        SDRAM_nCAS,
    output logic        SDRAM_nRAS,
    output logic        SDRAM_nWE
);

    // =========================================================================
    // 180-degree Inverted SDRAM_CLK Output
    // =========================================================================
`ifdef VERILATOR
    assign SDRAM_CLK = ~clk;
`else
    altddio_out #(
        .extend_oe_disable ("OFF"),
        .intended_device_family ("Cyclone V"),
        .invert_output     ("OFF"),
        .lpm_hint          ("UNUSED"),
        .lpm_type          ("altddio_out"),
        .oe_reg            ("UNREGISTERED"),
        .power_up_high     ("OFF"),
        .width             (1)
    ) u_sdram_clk_ddio (
        .datain_h  (1'b0),
        .datain_l  (1'b1),
        .outclock  (clk),
        .dataout   (SDRAM_CLK),
        .aclr      (1'b0),
        .aset      (1'b0),
        .oe        (1'b1),
        .oe_out    (),
        .outclocken(1'b1),
        .sclr      (1'b0),
        .sset      (1'b0)
    );
`endif

    // =========================================================================
    // Tri-State DQ Output & Negedge Read Capture (Dead-Center Eye Sampling)
    // =========================================================================
    (* fast_output_register = "ON" *) logic [15:0] dq_out;
    (* fast_output_enable_register = "ON" *) logic dq_oe;
    assign SDRAM_DQ = dq_oe ? dq_out : 16'hZZZZ;

    // Stage 1: fast IOB input reg on negedge clk; Stage 2: fabric reg on negedge clk
    // (gives full 10.0 ns negedge->negedge routing from IOB pad into core LAB, so
    //  the final negedge->posedge capture sits in the same LAB with >+3 ns slack!)
    (* fast_input_register = "ON" *) logic [15:0] dq_in_neg;
    logic [15:0] dq_in_neg_d1;
    always_ff @(negedge clk) begin
        dq_in_neg    <= SDRAM_DQ;
        dq_in_neg_d1 <= dq_in_neg;
    end

    // Registered command/address outputs (packed into Cyclone V IOBs)
    (* fast_output_register = "ON" *) logic [3:0]  cmd_r; // {nCS, nRAS, nCAS, nWE}
    (* fast_output_register = "ON" *) logic [12:0] a_r;
    (* fast_output_register = "ON" *) logic [1:0]  ba_r;
    (* fast_output_register = "ON" *) logic        dqm_r;

    assign {SDRAM_nCS, SDRAM_nRAS, SDRAM_nCAS, SDRAM_nWE} = cmd_r;
    assign SDRAM_A    = a_r;
    assign SDRAM_BA   = ba_r;
    assign SDRAM_DQML = dqm_r;
    assign SDRAM_DQMH = dqm_r;
    assign SDRAM_CKE  = 1'b1;

    localparam logic [3:0] CMD_NOP  = 4'b0111;
    localparam logic [3:0] CMD_ACT  = 4'b0011;
    localparam logic [3:0] CMD_RD   = 4'b0101;
    localparam logic [3:0] CMD_WR   = 4'b0100;
    localparam logic [3:0] CMD_PRE  = 4'b0010;
    localparam logic [3:0] CMD_REF  = 4'b0001;
    localparam logic [3:0] CMD_LMR  = 4'b0000;

    // Mode Register: Burst Length = 2 (001), Sequential (0), CAS = 3 (011), Burst Write (0)
    localparam logic [12:0] MODE_REG = 13'b000_0_00_011_0_001;

    // =========================================================================
    // Refresh Timer (750 cycles = 7.5 us @ 100 MHz)
    // =========================================================================
    logic [9:0] ref_cnt;
    logic       ref_due;

    // =========================================================================
    // Main FSM
    // =========================================================================
    typedef enum logic [4:0] {
        ST_INIT_WAIT  = 5'd0,
        ST_INIT_PRE   = 5'd1,
        ST_INIT_PRE_W = 5'd2,
        ST_INIT_REF   = 5'd3,
        ST_INIT_REF_W = 5'd4,
        ST_INIT_LMR   = 5'd5,
        ST_INIT_LMR_W = 5'd6,

        // Hardware boot self-test (writes 2 patterns, reads back & verifies)
        ST_BIST_PREP  = 5'd7,
        ST_BIST_WAIT  = 5'd8,
        ST_BIST_CHK   = 5'd9,

        ST_IDLE       = 5'd10,
        ST_REF_W      = 5'd11,

        // Active 32-bit (2-word burst) transaction
        ST_ACT_W      = 5'd12,
        ST_WR_HI      = 5'd13,
        ST_WR_REC     = 5'd14,
        ST_RD_WAIT    = 5'd15,
        ST_RD_LO      = 5'd16,
        ST_RD_HI      = 5'd17
    } state_t;

    state_t state;
    logic [15:0] wait_cnt;
    logic [3:0]  init_ref_cnt;
    logic [2:0]  bist_step;     // 0=wr0, 1=wr1, 2=rd0, 3=rd1
    logic        bist_active;

    logic        cur_we;
    logic [1:0]  cur_ba;
    logic [7:0]  cur_col;
    logic [31:0] cur_wdata;
    logic [15:0] rd_lo_r;

    // Local preserved reset register placed close to the SDRAM IOB bank
    // (eliminates cross-die fanout from global accel_rst_sync into fast output FFs)
    (* preserve *) logic rst_local;
    always_ff @(posedge clk) begin
        rst_local <= reset;
    end

    always_ff @(posedge clk) begin
        if (rst_local) begin
            state        <= ST_INIT_WAIT;
            wait_cnt     <= INIT_WAIT_CYCLES[15:0];
            init_ref_cnt <= 4'd0;
            bist_step    <= 3'd0;
            bist_active  <= 1'b1;
            init_done    <= 1'b0;
            sdram_ok     <= 1'b0;

            ref_cnt      <= 10'd0;
            ref_due      <= 1'b0;

            cmd_r        <= CMD_NOP;
            dqm_r        <= 1'b1;
            dq_oe        <= 1'b0;

            cur_we       <= 1'b0;
            cur_ba       <= 2'd0;
            cur_col      <= 8'd0;
            cur_wdata    <= 32'd0;
            rd_lo_r      <= 16'd0;
            ack          <= 1'b0;
            rdata        <= 32'd0;
        end else begin
            // Defaults every cycle
            cmd_r <= CMD_NOP;
            dq_oe <= 1'b0;
            ack   <= 1'b0;

            // Refresh timer runs continuously after init
            if (!bist_active || state >= ST_BIST_PREP) begin
                if (ref_cnt == 10'd749) begin
                    ref_cnt <= 10'd0;
                    ref_due <= 1'b1;
                end else begin
                    ref_cnt <= ref_cnt + 10'd1;
                end
            end

            case (state)
                // -------------------------------------------------------------
                // JEDEC Power-On Initialization Sequence
                // -------------------------------------------------------------
                ST_INIT_WAIT: begin
                    dqm_r <= 1'b1;
                    if (wait_cnt == 16'd0) begin
                        state <= ST_INIT_PRE;
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                ST_INIT_PRE: begin
                    cmd_r    <= CMD_PRE;
                    a_r      <= 13'b0_0100_0000_0000; // A[10]=1: Precharge All Banks
                    wait_cnt <= 16'd2;
                    state    <= ST_INIT_PRE_W;
                end

                ST_INIT_PRE_W: begin
                    if (wait_cnt == 16'd0) begin
                        init_ref_cnt <= 4'd0;
                        state        <= ST_INIT_REF;
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                ST_INIT_REF: begin
                    cmd_r    <= CMD_REF;
                    wait_cnt <= 16'd7; // tRFC >= 70 ns
                    state    <= ST_INIT_REF_W;
                end

                ST_INIT_REF_W: begin
                    if (wait_cnt == 16'd0) begin
                        if (init_ref_cnt == 4'd7) begin
                            state <= ST_INIT_LMR;
                        end else begin
                            init_ref_cnt <= init_ref_cnt + 4'd1;
                            state        <= ST_INIT_REF;
                        end
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                ST_INIT_LMR: begin
                    cmd_r    <= CMD_LMR;
                    ba_r     <= 2'd0;
                    a_r      <= MODE_REG;
                    wait_cnt <= 16'd2;
                    state    <= ST_INIT_LMR_W;
                end

                ST_INIT_LMR_W: begin
                    if (wait_cnt == 16'd0) begin
                        dqm_r       <= 1'b0;
                        bist_active <= 1'b1;
                        bist_step   <= 3'd0;
                        state       <= ST_BIST_PREP;
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                // -------------------------------------------------------------
                // Boot Self-Test (verifies physical SDRAM presence & integrity)
                // -------------------------------------------------------------
                ST_BIST_PREP: begin
                    cur_we    <= (bist_step < 3'd2);
                    cur_ba    <= 2'd0;
                    cur_col   <= (bist_step == 3'd0 || bist_step == 3'd2) ? 8'd0 : 8'd1;
                    cur_wdata <= (bist_step == 3'd0) ? 32'hA55A_5AA5 : 32'h3C3C_C3C3;
                    cmd_r     <= CMD_ACT;
                    ba_r      <= 2'd0;
                    a_r       <= 13'd0;
                    wait_cnt  <= 16'd1; // tRCD = 2 cycles (ACT cycle + 1 wait)
                    state     <= ST_ACT_W;
                end

                ST_BIST_WAIT: begin
                    state <= ST_BIST_CHK;
                end

                ST_BIST_CHK: begin
                    if (bist_step == 3'd0 || bist_step == 3'd1) begin
                        bist_step <= bist_step + 3'd1;
                        state     <= ST_BIST_PREP;
                    end else if (bist_step == 3'd2) begin
                        if (rdata == 32'hA55A_5AA5) begin
                            bist_step <= 3'd3;
                            state     <= ST_BIST_PREP;
                        end else begin
                            bist_active <= 1'b0;
                            sdram_ok    <= 1'b0;
                            init_done   <= 1'b1;
                            state       <= ST_IDLE;
                        end
                    end else begin
                        bist_active <= 1'b0;
                        sdram_ok    <= (rdata == 32'h3C3C_C3C3);
                        init_done   <= 1'b1;
                        state       <= ST_IDLE;
                    end
                end

                // -------------------------------------------------------------
                // IDLE: prioritize refresh, then service incoming 32-bit req
                // -------------------------------------------------------------
                ST_IDLE: begin
                    if (ref_due) begin
                        ref_due  <= 1'b0;
                        cmd_r    <= CMD_REF;
                        wait_cnt <= 16'd7;
                        state    <= ST_REF_W;
                    end else if (req && !ack) begin
                        cur_we    <= we;
                        cur_ba    <= addr[18:17];
                        cur_col   <= addr[7:0];
                        cur_wdata <= wdata;
                        cmd_r     <= CMD_ACT;
                        ba_r      <= addr[18:17];
                        a_r       <= {4'd0, addr[16:8]}; // Row 0..511 (universal 32/64/128 MB)
                        wait_cnt  <= 16'd1;              // tRCD = 20 ns
                        state     <= ST_ACT_W;
                    end
                end

                ST_REF_W: begin
                    if (wait_cnt == 16'd0) begin
                        state <= ST_IDLE;
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                // -------------------------------------------------------------
                // Issue Burst-2 READ or WRITE with Auto-Precharge (A[10] = 1)
                // -------------------------------------------------------------
                ST_ACT_W: begin
                    if (wait_cnt == 16'd0) begin
                        ba_r <= cur_ba;
                        a_r  <= {2'b00, 1'b1, 1'b0, cur_col, 1'b0}; // A[10]=1 auto-precharge, Col A[8:0]
                        if (cur_we) begin
                            cmd_r  <= CMD_WR;
                            dq_out <= cur_wdata[15:0];
                            dq_oe  <= 1'b1;
                            state  <= ST_WR_HI;
                        end else begin
                            cmd_r    <= CMD_RD;
                            wait_cnt <= 16'd4; // CAS=3 + registered cmd + 2-stage negedge capture
                            state    <= ST_RD_WAIT;
                        end
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                // Write word 1 (upper 16 bits) + tWR/tRP recovery
                ST_WR_HI: begin
                    dq_out   <= cur_wdata[31:16];
                    dq_oe    <= 1'b1;
                    wait_cnt <= 16'd3; // tWR (2) + tRP (2)
                    state    <= ST_WR_REC;
                end

                ST_WR_REC: begin
                    if (wait_cnt == 16'd0) begin
                        if (bist_active) begin
                            state <= ST_BIST_CHK;
                        end else begin
                            ack   <= 1'b1;
                            state <= ST_IDLE;
                        end
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                // Read wait for CAS=3 + 180-deg inverted clock + negedge IOB capture
                ST_RD_WAIT: begin
                    if (wait_cnt == 16'd0) begin
                        state <= ST_RD_LO;
                    end else begin
                        wait_cnt <= wait_cnt - 16'd1;
                    end
                end

                ST_RD_LO: begin
                    rd_lo_r <= dq_in_neg_d1;
                    state   <= ST_RD_HI;
                end

                ST_RD_HI: begin
                    rdata <= {dq_in_neg_d1, rd_lo_r};
                    if (bist_active) begin
                        state <= ST_BIST_CHK;
                    end else begin
                        ack   <= 1'b1;
                        state <= ST_IDLE;
                    end
                end

                default: state <= ST_IDLE;
            endcase
        end
    end

endmodule
