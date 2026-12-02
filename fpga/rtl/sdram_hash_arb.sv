// =============================================================================
// sdram_hash_arb.sv — 4-Lane Round-Robin Arbiter & Boot Clear for SDRAM Chains
//
// Each Zstd lane i (0..3) gets its own dedicated 512 KiB SDRAM bank (BA = i):
//   addr[16:0] = 0..65535       -> 64K-entry hash head table (256 KiB)
//   addr[16:0] = 65536..98303   -> 32K-entry linked chain table (128 KiB)
//
// On boot (after sdram_ctrl passes BIST and asserts sdram_ok), clears all
// 4 x 65,536 head table entries to 0 (~21 ms once on boot), then asserts
// sdram_ready and arbitrates 4 parallel Zstd lanes with fair round-robin!
// =============================================================================
`timescale 1ns/1ps

module sdram_hash_arb #(
    parameter int NUM_LANES  = 4,
    parameter bit SKIP_CLEAR = 1'b0 // Set 1 only in quick unit tests if desired
)(
    input  logic        clk,
    input  logic        reset,

    // From sdram_ctrl
    input  logic        init_done,
    input  logic        sdram_ok,
    output logic        sd_req,
    output logic        sd_we,
    output logic [18:0] sd_addr,
    output logic [31:0] sd_wdata,
    input  logic        sd_ack,
    input  logic [31:0] sd_rdata,

    // Ready status (1 once SDRAM passed BIST AND head tables cleared)
    output logic        sdram_ready,

    // Per-lane hash/chain ports (unpacked arrays for clean generate indexing)
    input  logic [NUM_LANES-1:0] lane_req,
    input  logic [NUM_LANES-1:0] lane_we,
    input  logic [16:0]          lane_addr  [0:NUM_LANES-1],
    input  logic [31:0]          lane_wdata [0:NUM_LANES-1],
    output logic [NUM_LANES-1:0] lane_ack,
    output logic [31:0]          lane_rdata
);

    typedef enum logic [2:0] {
        A_WAIT_INIT = 3'd0,
        A_CLR_ISSUE = 3'd1,
        A_CLR_WAIT  = 3'd2,
        A_IDLE      = 3'd3,
        A_SERVE     = 3'd4
    } arb_state_t;

    arb_state_t st;
    logic [1:0]  clr_lane;
    logic [15:0] clr_idx;
    logic [1:0]  rr_ptr;
    logic [1:0]  cur_lane;

    assign lane_rdata = sd_rdata;

    // Fair round-robin lane picker (mask lane currently receiving lane_ack so it
    // has 1 cycle to drop or update lane_req/lane_addr before re-arbitration)
    wire [NUM_LANES-1:0] eff_req = lane_req & ~lane_ack;
    logic       any_req;
    logic [1:0] pick_lane;
    always_comb begin
        any_req   = 1'b0;
        pick_lane = rr_ptr;
        if (eff_req[rr_ptr]) begin
            any_req   = 1'b1;
            pick_lane = rr_ptr;
        end else if (eff_req[rr_ptr + 2'd1]) begin
            any_req   = 1'b1;
            pick_lane = rr_ptr + 2'd1;
        end else if (eff_req[rr_ptr + 2'd2]) begin
            any_req   = 1'b1;
            pick_lane = rr_ptr + 2'd2;
        end else if (eff_req[rr_ptr + 2'd3]) begin
            any_req   = 1'b1;
            pick_lane = rr_ptr + 2'd3;
        end
    end

    always_ff @(posedge clk) begin
        if (reset) begin
            st          <= A_WAIT_INIT;
            clr_lane    <= 2'd0;
            clr_idx     <= 16'd0;
            rr_ptr      <= 2'd0;
            cur_lane    <= 2'd0;
            sdram_ready <= 1'b0;
            sd_req      <= 1'b0;
            sd_we       <= 1'b0;
            sd_addr     <= 19'd0;
            sd_wdata    <= 32'd0;
            lane_ack    <= '0;
        end else begin
            lane_ack <= '0;

            case (st)
                A_WAIT_INIT: begin
                    if (init_done) begin
                        if (!sdram_ok) begin
                            // No working SDRAM detected: keep sdram_ready=0 safely
                            sdram_ready <= 1'b0;
                        end else if (SKIP_CLEAR) begin
                            sdram_ready <= 1'b1;
                            st          <= A_IDLE;
                        end else begin
                            clr_lane <= 2'd0;
                            clr_idx  <= 16'd0;
                            st       <= A_CLR_ISSUE;
                        end
                    end
                end

                A_CLR_ISSUE: begin
                    sd_req   <= 1'b1;
                    sd_we    <= 1'b1;
                    sd_addr  <= {clr_lane, 1'b0, clr_idx};
                    sd_wdata <= 32'd0;
                    st       <= A_CLR_WAIT;
                end

                A_CLR_WAIT: begin
                    if (sd_ack) begin
                        sd_req <= 1'b0;
                        if (clr_idx == 16'hFFFF) begin
                            clr_idx <= 16'd0;
                            if (clr_lane == 2'd3) begin
                                sdram_ready <= 1'b1;
                                st          <= A_IDLE;
                            end else begin
                                clr_lane <= clr_lane + 2'd1;
                                st       <= A_CLR_ISSUE;
                            end
                        end else begin
                            clr_idx <= clr_idx + 16'd1;
                            st      <= A_CLR_ISSUE;
                        end
                    end
                end

                A_IDLE: begin
                    if (any_req) begin
                        cur_lane <= pick_lane;
                        rr_ptr   <= pick_lane + 2'd1;
                        sd_req   <= 1'b1;
                        sd_we    <= lane_we[pick_lane];
                        sd_addr  <= {pick_lane, lane_addr[pick_lane]};
                        sd_wdata <= lane_wdata[pick_lane];
                        st       <= A_SERVE;
                    end
                end

                A_SERVE: begin
                    if (sd_ack) begin
                        sd_req             <= 1'b0;
                        lane_ack[cur_lane] <= 1'b1;
                        st                 <= A_IDLE;
                    end
                end

                default: st <= A_WAIT_INIT;
            endcase
        end
    end

endmodule
