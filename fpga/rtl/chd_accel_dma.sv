// =============================================================================
// chd_accel_dma.sv — Phase 3 Multi-Lane DDR3 DMA & Accelerator Top Controller
//
// Connects 4 parallel RFC 8878 `zstd_lane` engines + 1 streaming `sha1_stream`
// + 1 `crc16_ccitt` engine onto MiSTer's 64-bit `f2h_sdram1` (`DDRAM_*`) bus
// at physical DDR3 base `0x3000_0000` (word base `29'h0600_0000`).
//
// Backward-compatible with Phase 0 `chd_probe` (Words 0..5 + PING/ADD_ONE).
//
// Shared DDR3 Window (`0x3000_0000 .. 0x3004_FFFF`, 320 KiB):
//   +0x00000 (Word 0)  FPGA->ARM : {VER_MAJ=1, VER_MIN=0, NUM_LANES=4, CAPS=0x07, MAGIC="CHDZ"}
//   +0x00008 (Word 1)  FPGA->ARM : heartbeat_cnt[63:0] (100 MHz live counter)
//   +0x00010 (Word 2)  ARM->FPGA : {cmd_seq[31:0], cmd_opcode[31:0]} (doorbell)
//   +0x00018 (Word 3)  ARM->FPGA : cmd_arg0[63:0]
//   +0x00020 (Word 4)  FPGA->ARM : {ack_seq[31:0], status_code[31:0]} (completion)
//   +0x00028 (Word 5)  FPGA->ARM : resp_val0[63:0]
//   +0x00030 (Word 6)  FPGA->ARM : sha1_digest_w0 = {h0[31:0], h1[31:0]}
//   +0x00038 (Word 7)  FPGA->ARM : sha1_digest_w1 = {h2[31:0], h3[31:0]}
//   +0x00040 (Word 8)  FPGA->ARM : sha1_digest_w2 = {h4[31:0], 32'd0}
//   +0x00048 (Word 9)  ARM->FPGA : cmd_arg1[63:0]
//   +0x00050 (Word 10) FPGA->ARM : resp_val1[63:0] (fused CRC-16s for CMD_ZSTD_SHA_BATCH)
//
//   +0x01000 + k*0x6000 (Word 512   + k*3072): Zstd Lane k Input  (24 KiB each, k=0..3)
//   +0x19000 + k*0x6000 (Word 12800 + k*3072): Zstd Lane k Output (24 KiB each, k=0..3)
//   +0x31000            (Word 25088)         : SHA-1 / CRC-16 Stream Buffer (80 KiB)
//   +0x45000            (Word 35328)         : 80x30 HDMI Text VRAM Buffer (4800 B = 600 words)
//
// Opcodes:
//   0x0000_0000 : CMD_NOP
//   0x0000_0001 : CMD_PING_XOR   -> resp_val0 = arg0 ^ 64'hCAFE_BABE_4348_445A
//   0x0000_0002 : CMD_ADD_ONE    -> resp_val0 = arg0 + 1
//   0x0000_0010 : CMD_ZSTD_BATCH -> arg0={len3,len2,len1,len0}, arg1[3:0]=lane_mask
//                                   resp_val0={out_len3,out_len2,out_len1,out_len0}
//   0x0000_0011 : CMD_ZSTD_SHA_BATCH -> Fused single-buffer SHA-1 + CRC-16 + ECC-zero + Zstd!
//                                   arg0[15:0]=hunk_base_len (9408 or 18816),
//                                   arg0[19:16]=sha_slot_count (1..4),
//                                   arg0[23:20]=zstd_lane_mask (4b),
//                                   arg0[27:24]=fph (4 or 8)
//                                   arg1[31:0]={ecc_mask3,ecc_mask2,ecc_mask1,ecc_mask0}
//                                   resp_val0={out_len3..0}, resp_val1(Word10)={crc3..0}
//   0x0000_0020 : CMD_SHA1_INIT  -> resets streaming SHA-1 core to NIST IV
//   0x0000_0021 : CMD_SHA1_UPDATE-> arg0[31:0]=byte_len (<=81920),
//                                   arg0[32]=do_finish, arg0[33]=do_crc16,
//                                   arg1[15:0]=crc_hunkbytes
//                                   resp_val0={crc3,crc2,crc1,crc0}, Words 6..8=digest if finished
//   0x0000_0022 : CMD_SHA1_FINAL -> finalizes SHA-1 -> Words 6..8=digest
//   0x0000_0030 : CMD_VIDEO_WRITE-> arg0[15:0]=word_count (1..600 -> DMA +0x45000 to text_vram;
//                                   0 -> return to built-in hardware splash screen)
//   0x0000_0031 : CMD_READ_OSD   -> resp_val0 = {4'd0, osd_status[31:16], trig_extract, trig_cancel,
//                                                joy_edge[11:0], joy_live[11:0],
//                                                trig_conv, trig_rip, osd_status[15:0]}
//                                   (sticky rising-edge triggers & pad presses auto-cleared on read)
//   0x0000_0032 : CMD_WRITE_OSD  -> arg0[31:0] pushed to MiSTer Core OSD via hps_io.status_set
//                                   (masks out momentary reset/trigger bits [0],[8],[12],[14],[21] & [31:30])
//   0x0000_0040 : CMD_FLAC_ENCODE-> arg0[15:0]=frames_per_hunk (1 or 2 x 2352 stereo samples),
//                                   arg1[3:0]=slot_mask (1..4 audio hunks in slots 0..3)
//                                   resp_val0={out_len3,out_len2,out_len1,out_len0}
// =============================================================================
`timescale 1ns/1ps

module chd_accel_dma #(
    parameter [28:0] MAILBOX_WORD_BASE = 29'h0600_0000, // 0x3000_0000 >> 3
    parameter  [7:0] VER_MAJ           = 8'd1,
    parameter  [7:0] VER_MIN           = 8'd9,
    parameter int    NUM_LANES         = 4,             // 1..4 parallel Zstd lanes
    parameter  [7:0] CAPS_FLAGS        = 8'h7F,         // b0..5 + b6=zstd_high_comp; b7=sdram_chains (dynamic)
    parameter [15:0] POLL_INTERVAL     = 16'd128,       // ~1.28 us @ 100 MHz
    parameter bit    USE_SDRAM_CHAINS  = 1'b0,          // 1 = 64K x 16-deep SDRAM hash chains
    parameter bit    SDRAM_SKIP_CLEAR  = 1'b0           // 1 = skip 21 ms clear (sim only)
) (
    input  logic        clk,
    input  logic        reset,

    // Avalon-MM 64-bit Master (connected to MiSTer DDRAM_*)
    output logic [28:0] ddram_addr,
    output logic [7:0]  ddram_burstcnt,
    input  logic        ddram_busy,
    input  logic [63:0] ddram_dout,
    input  logic        ddram_dout_ready,
    output logic        ddram_rd,
    output logic [63:0] ddram_din,
    output logic [7:0]  ddram_be,
    output logic        ddram_we,

    // Optional external 16-bit SDRAM controller interface (active when USE_SDRAM_CHAINS=1)
    input  logic        sd_init_done,
    input  logic        sd_ok,
    output logic        sd_req,
    output logic        sd_we,
    output logic [18:0] sd_addr,
    output logic [31:0] sd_wdata,
    input  logic        sd_ack,
    input  logic [31:0] sd_rdata,

    // MiSTer Core OSD switches, unified gamepad/PS2 state, OSD writeback & HDMI VRAM port
    input  logic [31:0] osd_status,
    input  logic [11:0] joy_state,
    output logic [31:0] osd_set_val,
    output logic        osd_set_tgl,
    output logic        vram_wr_en,
    output logic [9:0]  vram_wr_addr,
    output logic [63:0] vram_wr_data,
    output logic        video_active,

    output logic        cmd_activity
);

    localparam [31:0] MAGIC_CHDZ     = 32'h4348_445A;
    localparam [63:0] PING_XOR_MASK  = 64'hCAFE_BABE_4348_445A;

    localparam [31:0] CMD_NOP        = 32'h0000_0000;
    localparam [31:0] CMD_PING_XOR   = 32'h0000_0001;
    localparam [31:0] CMD_ADD_ONE    = 32'h0000_0002;
    localparam [31:0] CMD_ZSTD_BATCH     = 32'h0000_0010;
    localparam [31:0] CMD_ZSTD_SHA_BATCH = 32'h0000_0011;
    localparam [31:0] CMD_SHA1_INIT      = 32'h0000_0020;
    localparam [31:0] CMD_SHA1_UPDATE= 32'h0000_0021;
    localparam [31:0] CMD_SHA1_FINAL = 32'h0000_0022;
    localparam [31:0] CMD_VIDEO_WRITE= 32'h0000_0030;
    localparam [31:0] CMD_READ_OSD   = 32'h0000_0031;
    localparam [31:0] CMD_WRITE_OSD  = 32'h0000_0032;
    localparam [31:0] CMD_FLAC_ENCODE= 32'h0000_0040;

    localparam [31:0] STATUS_OK      = 32'h0000_0000;
    localparam [31:0] STATUS_BAD_ARG = 32'hFFFF_FFFD;
    localparam [31:0] STATUS_BAD_OP  = 32'hFFFF_FFFE;

    localparam [28:0] WORD_IN_BASE   = MAILBOX_WORD_BASE + 29'd512;   // +0x01000
    localparam [28:0] WORD_OUT_BASE  = MAILBOX_WORD_BASE + 29'd12800; // +0x19000
    localparam [28:0] WORD_SLOT_STEP = 29'd3072;                      // 24 KiB / 8
    localparam [28:0] WORD_SHA_BASE  = MAILBOX_WORD_BASE + 29'd25088; // +0x31000
    localparam [28:0] WORD_VID_BASE  = MAILBOX_WORD_BASE + 29'd35328; // +0x45000

    localparam [7:0]  NUM_LANES_U8   = NUM_LANES[7:0];
    logic             sdram_ready;
    wire [7:0]        dyn_caps       = {(USE_SDRAM_CHAINS && sdram_ready), CAPS_FLAGS[6:0]};
    wire [63:0]       word0_ident    = {VER_MAJ, VER_MIN, NUM_LANES_U8, dyn_caps, MAGIC_CHDZ};

    assign ddram_be = 8'hFF;

    wire rst_n = ~reset;

    // =========================================================================
    // Free-running 100 MHz Heartbeat Counter & Activity LED Stretcher
    // =========================================================================
    logic [63:0] cycle_cnt;
    logic [23:0] act_timer;
    always_ff @(posedge clk) begin
        if (reset) cycle_cnt <= 64'd0;
        else       cycle_cnt <= cycle_cnt + 64'd1;
    end

    // =========================================================================
    // Instantiate Parallel Zstd Lanes (always sized for 4 slots in registers;
    // lanes >= NUM_LANES tie off cleanly if NUM_LANES < 4)
    // =========================================================================
    logic        lane_in_wr_en   [0:3];
    logic [14:0] lane_in_wr_addr;
    logic [7:0]  lane_in_wr_data;
    logic        lane_start      [0:3];
    logic        z_high_comp;
    logic [14:0] lane_in_len     [0:3];
    /* verilator lint_off UNUSED */
    logic        lane_busy       [0:3];
    /* verilator lint_on UNUSED */
    logic        lane_done       [0:3];
    logic [15:0] lane_out_len    [0:3];
    logic [14:0] lane_out_rd_addr;
    logic [7:0]  lane_out_rd_data[0:3];
    logic [3:0]  lane_sd_req;
    logic [3:0]  lane_sd_we;
    logic [16:0] lane_sd_addr    [0:3];
    logic [31:0] lane_sd_wdata   [0:3];
    logic [3:0]  lane_sd_ack;
    logic [31:0] lane_sd_rdata;

    generate
        if (USE_SDRAM_CHAINS) begin : gen_sdram_arb
            sdram_hash_arb #(
                .NUM_LANES (4),
                .SKIP_CLEAR(SDRAM_SKIP_CLEAR)
            ) u_sdram_arb (
                .clk        (clk),
                .reset      (reset),
                .init_done  (sd_init_done),
                .sdram_ok   (sd_ok),
                .sd_req     (sd_req),
                .sd_we      (sd_we),
                .sd_addr    (sd_addr),
                .sd_wdata   (sd_wdata),
                .sd_ack     (sd_ack),
                .sd_rdata   (sd_rdata),
                .sdram_ready(sdram_ready),
                .lane_req   (lane_sd_req),
                .lane_we    (lane_sd_we),
                .lane_addr  (lane_sd_addr),
                .lane_wdata (lane_sd_wdata),
                .lane_ack   (lane_sd_ack),
                .lane_rdata (lane_sd_rdata)
            );
        end else begin : gen_no_sdram_arb
            /* verilator lint_off UNUSED */
            wire _unused_sd = &{1'b0, sd_init_done, sd_ok, sd_ack, sd_rdata,
                                lane_sd_req, lane_sd_we,
                                lane_sd_addr[0], lane_sd_addr[1], lane_sd_addr[2], lane_sd_addr[3],
                                lane_sd_wdata[0], lane_sd_wdata[1], lane_sd_wdata[2], lane_sd_wdata[3]};
            /* verilator lint_on UNUSED */
            assign sdram_ready   = 1'b0;
            assign sd_req        = 1'b0;
            assign sd_we         = 1'b0;
            assign sd_addr       = 19'd0;
            assign sd_wdata      = 32'd0;
            assign lane_sd_ack   = 4'd0;
            assign lane_sd_rdata = 32'd0;
        end
    endgenerate

    genvar g;
    generate
        for (g = 0; g < 4; g = g + 1) begin : gen_lanes
            if (g < NUM_LANES) begin : gen_active
                zstd_lane #(
                    .MAX_IN_BYTES    (20480),
                    .USE_SDRAM_CHAINS(USE_SDRAM_CHAINS)
                ) u_lane (
                    .clk         (clk),
                    .rst_n       (rst_n),
                    .in_wr_en    (lane_in_wr_en[g]),
                    .in_wr_addr  (lane_in_wr_addr),
                    .in_wr_data  (lane_in_wr_data),
                    .start       (lane_start[g]),
                    .high_comp   (z_high_comp),
                    .in_len      (lane_in_len[g]),
                    .busy        (lane_busy[g]),
                    .done        (lane_done[g]),
                    .out_len     (lane_out_len[g]),
                    .out_rd_addr (lane_out_rd_addr),
                    .out_rd_data (lane_out_rd_data[g]),
                    .sd_req      (lane_sd_req[g]),
                    .sd_we       (lane_sd_we[g]),
                    .sd_addr     (lane_sd_addr[g]),
                    .sd_wdata    (lane_sd_wdata[g]),
                    .sd_ack      (lane_sd_ack[g]),
                    .sd_rdata    (lane_sd_rdata)
                );
            end else begin : gen_stub
                assign lane_busy[g]        = 1'b0;
                assign lane_done[g]        = 1'b1;
                assign lane_out_len[g]     = 16'd0;
                assign lane_out_rd_data[g] = 8'd0;
                assign lane_sd_req[g]      = 1'b0;
                assign lane_sd_we[g]       = 1'b0;
                assign lane_sd_addr[g]     = 17'd0;
                assign lane_sd_wdata[g]    = 32'd0;
            end
        end
    endgenerate

    // =========================================================================
    // Instantiate Streaming SHA-1 & CCITT CRC-16 Cores
    // =========================================================================
    logic         sha_start;
    logic         sha_in_valid;
    logic [7:0]   sha_in_data;
    logic         sha_finish;
    logic         sha_in_ready;
    /* verilator lint_off UNUSED */
    logic         sha_busy;
    /* verilator lint_on UNUSED */
    logic         sha_done;
    logic [159:0] sha_digest;

    sha1_stream u_sha1 (
        .clk      (clk),
        .rst_n    (rst_n),
        .start    (sha_start),
        .in_valid (sha_in_valid),
        .in_data  (sha_in_data),
        .finish   (sha_finish),
        .in_ready (sha_in_ready),
        .busy     (sha_busy),
        .done     (sha_done),
        .digest   (sha_digest)
    );

    logic        crc_init;
    logic        crc_in_valid;
    logic [7:0]  crc_in_data;
    logic [15:0] crc_val;

    crc16_ccitt u_crc16 (
        .clk      (clk),
        .rst_n    (rst_n),
        .init     (crc_init),
        .in_valid (crc_in_valid),
        .in_data  (crc_in_data),
        .crc      (crc_val)
    );

    // =========================================================================
    // Hardware FLAC (cdfl) Frame Encoder (100 MHz, ~50-200 MB/s!)
    // =========================================================================
    logic        fl_in_wr_en;
    logic [11:0] fl_in_wr_addr;
    logic [31:0] fl_in_wr_data;
    logic        fl_start;
    logic [7:0]  fl_frame_num;
    /* verilator lint_off UNUSED */
    logic        fl_busy;
    /* verilator lint_on UNUSED */
    logic        fl_done;
    logic [13:0] fl_out_len;
    logic [13:0] fl_out_rd_addr;
    logic [7:0]  fl_out_rd_data;

    flac_enc u_flac_enc (
        .clk         (clk),
        .reset       (reset),
        .in_wr_en    (fl_in_wr_en),
        .in_wr_addr  (fl_in_wr_addr),
        .in_wr_data  (fl_in_wr_data),
        .start       (fl_start),
        .frame_num   (fl_frame_num),
        .busy        (fl_busy),
        .done        (fl_done),
        .out_len     (fl_out_len),
        .out_rd_addr (fl_out_rd_addr),
        .out_rd_data (fl_out_rd_data)
    );

    // =========================================================================
    // Main DMA & Mailbox Controller FSM
    // =========================================================================
    typedef enum logic [5:0] {
        S_INIT_CLR       = 6'd0,
        S_INIT_WR_MAGIC  = 6'd1,

        S_IDLE           = 6'd2,
        S_WR_MAGIC       = 6'd3,
        S_WR_HEARTBEAT   = 6'd4,
        S_RD_CMD_REQ     = 6'd5,
        S_RD_CMD_WAIT    = 6'd6,
        S_RD_ARG0_REQ    = 6'd7,
        S_RD_ARG0_WAIT   = 6'd8,
        S_RD_ARG1_REQ    = 6'd9,
        S_RD_ARG1_WAIT   = 6'd10,
        S_EXEC_DISPATCH  = 6'd11,

        // ZSTD Batch: Phase A (DMA read DDR3 -> lane BRAM + staggered launch)
        S_ZL_NEXT        = 6'd12,
        S_ZL_BURST_REQ   = 6'd13,
        S_ZL_BURST_CAP   = 6'd14,
        S_ZL_UNPACK      = 6'd15,
        S_ZL_LAUNCH      = 6'd16,

        // ZSTD Batch: Phase B (Wait done + pack lane BRAM -> DDR3 burst write)
        S_ZS_NEXT        = 6'd17,
        S_ZS_WAIT_DONE   = 6'd18,
        S_ZS_PACK_RD     = 6'd19,
        S_ZS_PACK        = 6'd20,
        S_ZS_BURST_WR    = 6'd21,

        // SHA-1 + CRC-16 Streaming DMA
        S_SH_BURST_REQ   = 6'd22,
        S_SH_BURST_CAP   = 6'd23,
        S_SH_FEED        = 6'd24,
        S_SH_CRC_WAIT    = 6'd31,
        S_SH_CRC_CAP     = 6'd25,
        S_SH_FIN_SYNC    = 6'd32,
        S_SH_FIN_WAIT_RDY= 6'd26,
        S_SH_FIN_WAIT    = 6'd27,
        S_SH_WR_DIGEST   = 6'd28,

        // Video Text VRAM DMA (+0x45000 -> text_vram)
        S_VID_BURST_REQ  = 6'd33,
        S_VID_BURST_CAP  = 6'd34,

        // Hardware FLAC Batch DMA (slots 0..3, 1..2 x 2352 stereo samples/slot)
        S_FL_NEXT        = 6'd35,
        S_FL_RD_REQ      = 6'd36,
        S_FL_RD_CAP      = 6'd37,
        S_FL_UNPACK      = 6'd38,
        S_FL_WAIT_DONE   = 6'd39,
        S_FL_PACK_RD     = 6'd40,
        S_FL_PACK        = 6'd41,
        S_FL_BURST_WR    = 6'd42,

        // Fused ZSTD + SHA-1 + CRC-16 + ECC-Zero Single-Pass DMA (v1.6)
        S_ZF_NEXT        = 6'd43,
        S_ZF_BURST_REQ   = 6'd44,
        S_ZF_BURST_CAP   = 6'd45,
        S_ZF_UNPACK      = 6'd46,
        S_ZF_SUBZERO     = 6'd47,
        S_ZF_CRC_WAIT    = 6'd48,
        S_ZF_CRC_CAP     = 6'd49,

        // Command completion
        S_WR_RESP        = 6'd29,
        S_WR_RESP1       = 6'd50,
        S_WR_ACK         = 6'd30
    } state_t;

    state_t      state;
    logic [3:0]  init_step;
    logic [15:0] poll_cnt;
    logic [7:0]  hb_div;
    logic [31:0] last_cmd_seq;
    logic [31:0] cur_cmd_seq;
    logic [31:0] cur_opcode;
    logic [63:0] cur_arg0;
    /* verilator lint_off UNUSED */
    logic [63:0] cur_arg1;
    /* verilator lint_on UNUSED */
    logic [63:0] resp_val0;
    logic [63:0] resp_val1;
    logic        has_resp_val1;
    logic [31:0] resp_status;

    // 8 x 64-bit (64-byte) burst staging buffer
    logic [63:0] burst_buf [0:7];
    logic [3:0]  burst_n;       // 1..8 words in current burst
    logic [3:0]  burst_idx;     // 0..7 word cursor
    logic [5:0]  byte_in_burst; // 0..63 byte cursor inside burst_buf
    logic [5:0]  burst_bytes;   // 1..64 valid bytes in current burst

    // Active DMA transfer tracking
    logic [28:0] ddr_word_ptr;
    logic [16:0] xfer_rem_bytes;
    logic [14:0] lane_byte_ptr;

    // Zstd batch control
    logic [3:0]  z_lane_mask;
    logic [1:0]  z_cur_lane;
    logic [2:0]  z_lane_iter;   // 0..4
    logic [3:0]  z_lane_armed;
    logic [3:0]  z_lane_launched;
    logic [3:0]  z_done_latched;
    logic [15:0] z_out_len_latched [0:3];
    logic [63:0] pack_word;
    logic [2:0]  pack_byte_pos;
    logic [3:0]  pack_word_cnt;

    // SHA-1 + CRC-16 control
    logic        sha_active;      // 1 after CMD_SHA1_INIT until finalize completes (prevents ING_IDLE hang)
    logic        sh_do_finish;
    logic        sh_do_crc16;
    logic [15:0] sh_crc_hunkbytes;
    logic [15:0] sh_crc_byte_cnt;
    logic [1:0]  sh_crc_slot;
    logic [15:0] sh_crc_res [0:3];
    logic [1:0]  sh_digest_step;

    // Video Text VRAM DMA control & sticky OSD action triggers (status[8]=rip, status[12]=convert)
    logic [9:0]  vid_words_rem;
    logic [9:0]  vid_wr_ptr;
    logic [3:0]  vid_bcnt;
    logic [31:0] osd_sync1, osd_sync2;
    logic        osd_prev_rip, osd_prev_conv, osd_prev_cancel, osd_prev_extract;
    logic        osd_trig_rip, osd_trig_conv, osd_trig_cancel, osd_trig_extract;
    logic [11:0] joy_sync1, joy_sync2, joy_prev, joy_edge;
    assign vid_bcnt = (vid_words_rem >= 10'd8) ? 4'd8 : vid_words_rem[3:0];

    // Fused Zstd+SHA-1+CRC-16+ECC-zero state (v1.6)
    logic [2:0]  zf_slot_count;      // 1..4 sequential slots to SHA-1/CRC-16
    logic [7:0]  zf_ecc_masks [0:3]; // 8-bit per-frame ECC-zero mask for slots 0..3
    logic [11:0] zf_sec_byte;        // 0..2351 byte offset inside current CD sector
    logic [2:0]  zf_frame_idx;       // 0..7 frame index inside current hunk
    logic [6:0]  zf_sub_rem;         // 96..1 remaining zero subcode bytes to feed SHA-1/CRC-16
    logic [5:0]  zf_sha_blk_cnt;     // 0..63 byte offset within current 64-byte SHA-1 block
    logic        zf_sha_pause;       // 1-cycle bubble after byte 63 so registered sha_in_valid sees sha_in_ready
    wire         zf_ecc_en   = zf_ecc_masks[z_cur_lane][zf_frame_idx];
    wire         zf_ecc_zero = zf_ecc_en && ((zf_sec_byte < 12'd12) || (zf_sec_byte >= 12'd2076));

    // Hardware FLAC batch control
    logic [1:0]  fl_num_frames;     // 1 (4-frame hunk) or 2 (8-frame hunk)
    logic [1:0]  fl_frame_idx;      // 0..1
    logic [11:0] fl_sample_ptr;     // 0..2351
    logic [3:0]  fl_unpack_idx;     // 0..15 stereo samples per 8-word burst
    logic [13:0] fl_frame_bytes;    // encoded bytes in current FLAC frame
    logic [13:0] fl_rd_ptr;         // 0..fl_frame_bytes-1
    logic [15:0] fl_slot_out_bytes; // total bytes across 1..2 frames in current slot
    logic [15:0] fl_out_len_latched [0:3];
    logic [28:0] fl_in_ddr_ptr;
    logic [28:0] fl_out_ddr_ptr;
    logic        fl_slot_finishing; // 1 when flushing final burst of current slot
    logic [1:0]  fl_launch_pipe;    // 2-cycle delay after fl_start so old fl_done clears

    // Helper: select byte `byte_in_burst` from `burst_buf[0..7]`
    logic [63:0] cur_burst_word;
    logic [7:0]  cur_burst_byte;
    always_comb begin
        cur_burst_word = burst_buf[byte_in_burst[5:3]];
        case (byte_in_burst[2:0])
            3'd0: cur_burst_byte = cur_burst_word[7:0];
            3'd1: cur_burst_byte = cur_burst_word[15:8];
            3'd2: cur_burst_byte = cur_burst_word[23:16];
            3'd3: cur_burst_byte = cur_burst_word[31:24];
            3'd4: cur_burst_byte = cur_burst_word[39:32];
            3'd5: cur_burst_byte = cur_burst_word[47:40];
            3'd6: cur_burst_byte = cur_burst_word[55:48];
            3'd7: cur_burst_byte = cur_burst_word[63:56];
        endcase
    end

    // Helper: word base address for lane input/output slot `k` (0..3)
    function automatic logic [28:0] in_slot_base(input logic [1:0] k);
        case (k)
            2'd0: in_slot_base = WORD_IN_BASE;
            2'd1: in_slot_base = WORD_IN_BASE + WORD_SLOT_STEP;
            2'd2: in_slot_base = WORD_IN_BASE + (WORD_SLOT_STEP << 1);
            2'd3: in_slot_base = WORD_IN_BASE + WORD_SLOT_STEP + (WORD_SLOT_STEP << 1);
        endcase
    endfunction

    function automatic logic [28:0] out_slot_base(input logic [1:0] k);
        case (k)
            2'd0: out_slot_base = WORD_OUT_BASE;
            2'd1: out_slot_base = WORD_OUT_BASE + WORD_SLOT_STEP;
            2'd2: out_slot_base = WORD_OUT_BASE + (WORD_SLOT_STEP << 1);
            2'd3: out_slot_base = WORD_OUT_BASE + WORD_SLOT_STEP + (WORD_SLOT_STEP << 1);
        endcase
    endfunction

    // Helper: compute next burst size (1..8 words) from remaining bytes
    logic [16:0] rem_words_full;
    logic [3:0]  next_burst_words;
    logic [5:0]  next_burst_bytes;
    always_comb begin
        rem_words_full = (xfer_rem_bytes + 17'd7) >> 3;
        if (rem_words_full >= 17'd8) begin
            next_burst_words = 4'd8;
            next_burst_bytes = 6'd0; // encoded as 64 via >=64 check; use 7-bit below
        end else begin
            next_burst_words = rem_words_full[3:0];
            next_burst_bytes = xfer_rem_bytes[5:0];
        end
    end
    // Clean 7-bit valid byte count for current burst (1..64)
    logic [6:0] next_burst_bytes_7;
    always_comb begin
        if (xfer_rem_bytes >= 17'd64) next_burst_bytes_7 = 7'd64;
        else                          next_burst_bytes_7 = xfer_rem_bytes[6:0];
    end
    logic [6:0] cur_burst_bytes_7;

    // Helper: selected lane output byte
    logic [7:0] sel_lane_out_byte;
    always_comb begin
        case (z_cur_lane)
            2'd0: sel_lane_out_byte = lane_out_rd_data[0];
            2'd1: sel_lane_out_byte = lane_out_rd_data[1];
            2'd2: sel_lane_out_byte = lane_out_rd_data[2];
            2'd3: sel_lane_out_byte = lane_out_rd_data[3];
        endcase
    end

    // Helper: place byte into 64-bit little-endian word
    function automatic logic [63:0] put_byte_le64(
        input logic [63:0] w,
        input logic [2:0]  bidx,
        input logic [7:0]  val
    );
        logic [63:0] res;
        begin
            res = w;
            case (bidx)
                3'd0: res[7:0]   = val;
                3'd1: res[15:8]  = val;
                3'd2: res[23:16] = val;
                3'd3: res[31:24] = val;
                3'd4: res[39:32] = val;
                3'd5: res[47:40] = val;
                3'd6: res[55:48] = val;
                3'd7: res[63:56] = val;
            endcase
            put_byte_le64 = res;
        end
    endfunction

    // Combinational lane validation for CMD_ZSTD_BATCH
    logic [3:0]  disp_mask;
    logic        disp_args_bad;
    always_comb begin
        if (cur_arg1[3:0] != 4'd0) begin
            disp_mask = cur_arg1[3:0];
        end else begin
            disp_mask = {
                (cur_arg0[63:48] != 16'd0),
                (cur_arg0[47:32] != 16'd0),
                (cur_arg0[31:16] != 16'd0),
                (cur_arg0[15:0]  != 16'd0)
            };
        end
        disp_args_bad =
            (disp_mask[0] && (cur_arg0[15:0]  > 16'd20480 || NUM_LANES < 1)) ||
            (disp_mask[1] && (cur_arg0[31:16] > 16'd20480 || NUM_LANES < 2)) ||
            (disp_mask[2] && (cur_arg0[47:32] > 16'd20480 || NUM_LANES < 3)) ||
            (disp_mask[3] && (cur_arg0[63:48] > 16'd20480 || NUM_LANES < 4));
    end

    // Combinational lane validation for CMD_ZSTD_SHA_BATCH (v1.6)
    logic        zf_args_bad;
    always_comb begin
        zf_args_bad =
            !((cur_arg0[27:24] == 4'd4 && cur_arg0[15:0] == 16'd9408) ||
              (cur_arg0[27:24] == 4'd8 && cur_arg0[15:0] == 16'd18816)) ||
            (cur_arg0[19:16] == 4'd0 || cur_arg0[19:16] > 4'd4) ||
            (cur_arg0[20] && (NUM_LANES < 1 || cur_arg0[19:16] < 4'd1)) ||
            (cur_arg0[21] && (NUM_LANES < 2 || cur_arg0[19:16] < 4'd2)) ||
            (cur_arg0[22] && (NUM_LANES < 3 || cur_arg0[19:16] < 4'd3)) ||
            (cur_arg0[23] && (NUM_LANES < 4 || cur_arg0[19:16] < 4'd4));
    end

    // Suppress unused next_burst_bytes (we use next_burst_bytes_7)
    /* verilator lint_off UNUSED */
    wire [5:0] unused_nbb = next_burst_bytes;
    /* verilator lint_on UNUSED */

    integer k;

    always_ff @(posedge clk) begin
        if (reset) begin
            state             <= S_INIT_CLR;
            init_step         <= 4'd0;
            ddram_addr        <= MAILBOX_WORD_BASE;
            ddram_burstcnt    <= 8'd1;
            ddram_rd          <= 1'b0;
            ddram_we          <= 1'b0;
            ddram_din         <= 64'd0;
            poll_cnt          <= 16'd0;
            hb_div            <= 8'd0;
            last_cmd_seq      <= 32'd0;
            cur_cmd_seq       <= 32'd0;
            cur_opcode        <= 32'd0;
            cur_arg0          <= 64'd0;
            cur_arg1          <= 64'd0;
            resp_val0         <= 64'd0;
            resp_val1         <= 64'd0;
            has_resp_val1     <= 1'b0;
            resp_status       <= STATUS_OK;
            act_timer         <= 24'd0;
            cmd_activity      <= 1'b0;

            burst_n           <= 4'd1;
            burst_idx         <= 4'd0;
            byte_in_burst     <= 6'd0;
            burst_bytes       <= 6'd0;
            cur_burst_bytes_7 <= 7'd0;
            ddr_word_ptr      <= 29'd0;
            xfer_rem_bytes    <= 17'd0;
            lane_byte_ptr     <= 15'd0;

            z_lane_mask       <= 4'd0;
            z_cur_lane        <= 2'd0;
            z_lane_iter       <= 3'd0;
            z_lane_armed      <= 4'd0;
            z_lane_launched   <= 4'd0;
            z_done_latched    <= 4'd0;
            pack_word         <= 64'd0;
            pack_byte_pos     <= 3'd0;
            pack_word_cnt     <= 4'd0;

            lane_in_wr_addr   <= 15'd0;
            lane_in_wr_data   <= 8'd0;
            lane_out_rd_addr  <= 15'd0;
            for (k = 0; k < 4; k = k + 1) begin
                lane_in_wr_en[k]     <= 1'b0;
                lane_start[k]        <= 1'b0;
                lane_in_len[k]       <= 15'd0;
                z_out_len_latched[k] <= 16'd0;
                fl_out_len_latched[k]<= 16'd0;
                sh_crc_res[k]        <= 16'd0;
                zf_ecc_masks[k]      <= 8'd0;
            end
            zf_slot_count     <= 3'd0;
            zf_sec_byte       <= 12'd0;
            zf_frame_idx      <= 3'd0;
            zf_sub_rem        <= 7'd0;
            zf_sha_blk_cnt    <= 6'd0;
            zf_sha_pause      <= 1'b0;
            for (k = 0; k < 8; k = k + 1) begin
                burst_buf[k] <= 64'd0;
            end

            sha_start         <= 1'b0;
            sha_in_valid      <= 1'b0;
            sha_in_data       <= 8'd0;
            sha_finish        <= 1'b0;
            sha_active        <= 1'b0;
            crc_init          <= 1'b0;
            crc_in_valid      <= 1'b0;
            crc_in_data       <= 8'd0;
            sh_do_finish      <= 1'b0;
            sh_do_crc16       <= 1'b0;
            sh_crc_hunkbytes  <= 16'd0;
            sh_crc_byte_cnt   <= 16'd0;
            sh_crc_slot       <= 2'd0;
            sh_digest_step    <= 2'd0;
            vid_words_rem     <= 10'd0;
            vid_wr_ptr        <= 10'd0;
            vram_wr_en        <= 1'b0;
            vram_wr_addr      <= 10'd0;
            vram_wr_data      <= 64'd0;
            video_active      <= 1'b0;
            osd_sync1         <= 32'd0;
            osd_sync2         <= 32'd0;
            osd_prev_rip      <= 1'b0;
            osd_prev_conv     <= 1'b0;
            osd_prev_cancel   <= 1'b0;
            osd_prev_extract  <= 1'b0;
            osd_trig_rip      <= 1'b0;
            osd_trig_conv     <= 1'b0;
            osd_trig_cancel   <= 1'b0;
            osd_trig_extract  <= 1'b0;
            joy_sync1         <= 12'd0;
            joy_sync2         <= 12'd0;
            joy_prev          <= 12'd0;
            joy_edge          <= 12'd0;
            osd_set_val       <= 32'd0;
            osd_set_tgl       <= 1'b0;
            z_high_comp       <= 1'b0;
            fl_in_wr_en       <= 1'b0;
            fl_in_wr_addr     <= 12'd0;
            fl_in_wr_data     <= 32'd0;
            fl_start          <= 1'b0;
            fl_frame_num      <= 8'd0;
            fl_out_rd_addr    <= 14'd0;
            fl_num_frames     <= 2'd0;
            fl_frame_idx      <= 2'd0;
            fl_sample_ptr     <= 12'd0;
            fl_unpack_idx     <= 4'd0;
            fl_frame_bytes    <= 14'd0;
            fl_rd_ptr         <= 14'd0;
            fl_slot_out_bytes <= 16'd0;
            fl_in_ddr_ptr     <= 29'd0;
            fl_out_ddr_ptr    <= 29'd0;
            fl_slot_finishing <= 1'b0;
            fl_launch_pipe    <= 2'b00;
        end else begin
            osd_sync1         <= osd_status;
            osd_sync2         <= osd_sync1;
            osd_prev_rip      <= osd_sync2[8];
            osd_prev_conv     <= osd_sync2[12];
            osd_prev_cancel   <= osd_sync2[14];
            osd_prev_extract  <= osd_sync2[21];
            if (osd_sync2[8]  && !osd_prev_rip)     osd_trig_rip     <= 1'b1;
            if (osd_sync2[12] && !osd_prev_conv)    osd_trig_conv    <= 1'b1;
            if (osd_sync2[14] && !osd_prev_cancel)  osd_trig_cancel  <= 1'b1;
            if (osd_sync2[21] && !osd_prev_extract) osd_trig_extract <= 1'b1;
            joy_sync1         <= joy_state;
            joy_sync2         <= joy_sync1;
            joy_prev          <= joy_sync2;
            joy_edge          <= joy_edge | (joy_sync2 & ~joy_prev);
            vram_wr_en        <= 1'b0;
            fl_in_wr_en       <= 1'b0;
            fl_start          <= 1'b0;
            fl_launch_pipe    <= {fl_launch_pipe[0], fl_start};
            // Pipeline armed -> launched (2 cycles after lane_start so old lane_done has cleared)
            z_lane_launched <= z_lane_launched | z_lane_armed;
            z_lane_armed    <= 4'd0;

            // Default 1-cycle strobes low
            for (k = 0; k < 4; k = k + 1) begin
                lane_in_wr_en[k] <= 1'b0;
                lane_start[k]    <= 1'b0;
                // Capture lane completion ONLY after lane was launched in this batch
                if (z_lane_launched[k] && lane_done[k]) begin
                    z_done_latched[k]    <= 1'b1;
                    z_out_len_latched[k] <= lane_out_len[k];
                end
            end
            sha_start    <= 1'b0;
            sha_in_valid <= 1'b0;
            sha_finish   <= 1'b0;
            crc_init     <= 1'b0;
            crc_in_valid <= 1'b0;
            zf_sha_pause <= 1'b0;

            if (act_timer != 24'd0) begin
                act_timer    <= act_timer - 24'd1;
                cmd_activity <= 1'b1;
            end else begin
                cmd_activity <= 1'b0;
            end

            case (state)
                // -------------------------------------------------------------
                // Startup: zero Words 2, 4, 5, 6, 7, 8 then publish MAGIC Word 0
                // -------------------------------------------------------------
                S_INIT_CLR: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_din      <= 64'd0;
                        case (init_step)
                            4'd0: ddram_addr <= MAILBOX_WORD_BASE + 29'd2;
                            4'd1: ddram_addr <= MAILBOX_WORD_BASE + 29'd4;
                            4'd2: ddram_addr <= MAILBOX_WORD_BASE + 29'd5;
                            4'd3: ddram_addr <= MAILBOX_WORD_BASE + 29'd6;
                            4'd4: ddram_addr <= MAILBOX_WORD_BASE + 29'd7;
                            4'd5: ddram_addr <= MAILBOX_WORD_BASE + 29'd8;
                            default: ddram_addr <= MAILBOX_WORD_BASE + 29'd10;
                        endcase
                        ddram_we <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        if (init_step == 4'd6) begin
                            state <= S_INIT_WR_MAGIC;
                        end else begin
                            init_step <= init_step + 4'd1;
                        end
                    end
                end

                S_INIT_WR_MAGIC: begin
                    // In SDRAM-chain builds, wait for boot BIST + head clear (or BIST fail)
                    // before publishing MAGIC_CHDZ so ARM never observes a transient CAPS=0!
                    if (USE_SDRAM_CHAINS && !(sd_init_done && (!sd_ok || sdram_ready))) begin
                        // Hold until SDRAM controller finishes init/BIST and arbiter finishes clear
                    end else if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd0;
                        ddram_din      <= word0_ident;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        poll_cnt <= 16'd0;
                        hb_div   <= 8'd0;
                        state    <= S_WR_HEARTBEAT;
                    end
                end

                // -------------------------------------------------------------
                // Low-latency doorbell polling (~1.28 us) + periodic heartbeat
                // -------------------------------------------------------------
                S_IDLE: begin
                    if (poll_cnt >= POLL_INTERVAL) begin
                        poll_cnt <= 16'd0;
                        if (hb_div == 8'd0) begin
                            hb_div <= 8'd31; // refresh MAGIC+heartbeat every ~40 us
                            state  <= S_WR_MAGIC;
                        end else begin
                            hb_div <= hb_div - 8'd1;
                            state  <= S_RD_CMD_REQ;
                        end
                    end else begin
                        poll_cnt <= poll_cnt + 16'd1;
                    end
                end

                S_WR_MAGIC: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd0;
                        ddram_din      <= word0_ident;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        state    <= S_WR_HEARTBEAT;
                    end
                end

                S_WR_HEARTBEAT: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd1;
                        ddram_din      <= cycle_cnt;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        state    <= S_RD_CMD_REQ;
                    end
                end

                S_RD_CMD_REQ: begin
                    if (!ddram_rd) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd2;
                        ddram_rd       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd <= 1'b0;
                        state    <= S_RD_CMD_WAIT;
                    end
                end

                S_RD_CMD_WAIT: begin
                    if (ddram_dout_ready) begin
                        cur_opcode  <= ddram_dout[31:0];
                        cur_cmd_seq <= ddram_dout[63:32];
                        if (ddram_dout[63:32] != last_cmd_seq) begin
                            state <= S_RD_ARG0_REQ;
                        end else begin
                            state <= S_IDLE;
                        end
                    end
                end

                S_RD_ARG0_REQ: begin
                    if (!ddram_rd) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd3;
                        ddram_rd       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd <= 1'b0;
                        state    <= S_RD_ARG0_WAIT;
                    end
                end

                S_RD_ARG0_WAIT: begin
                    if (ddram_dout_ready) begin
                        cur_arg0 <= ddram_dout;
                        state    <= S_RD_ARG1_REQ;
                    end
                end

                S_RD_ARG1_REQ: begin
                    if (!ddram_rd) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd9;
                        ddram_rd       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd <= 1'b0;
                        state    <= S_RD_ARG1_WAIT;
                    end
                end

                S_RD_ARG1_WAIT: begin
                    if (ddram_dout_ready) begin
                        cur_arg1 <= ddram_dout;
                        state    <= S_EXEC_DISPATCH;
                    end
                end

                // -------------------------------------------------------------
                // Opcode Dispatch
                // -------------------------------------------------------------
                S_EXEC_DISPATCH: begin
                    act_timer     <= 24'h40_0000;
                    resp_status   <= STATUS_OK;
                    resp_val0     <= 64'd0;
                    resp_val1     <= 64'd0;
                    has_resp_val1 <= 1'b0;

                    case (cur_opcode)
                        CMD_NOP: begin
                            state <= S_WR_RESP;
                        end

                        CMD_PING_XOR: begin
                            resp_val0 <= cur_arg0 ^ PING_XOR_MASK;
                            state     <= S_WR_RESP;
                        end

                        CMD_ADD_ONE: begin
                            resp_val0 <= cur_arg0 + 64'd1;
                            state     <= S_WR_RESP;
                        end

                        CMD_ZSTD_BATCH: begin
                            if (disp_args_bad || (USE_SDRAM_CHAINS && !sdram_ready)) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else if (disp_mask == 4'd0) begin
                                resp_val0 <= 64'd0;
                                state     <= S_WR_RESP;
                            end else begin
                                z_lane_mask          <= disp_mask;
                                z_high_comp          <= cur_arg1[4];
                                lane_in_len[0]       <= cur_arg0[14:0];
                                lane_in_len[1]       <= cur_arg0[30:16];
                                lane_in_len[2]       <= cur_arg0[46:32];
                                lane_in_len[3]       <= cur_arg0[62:48];
                                z_lane_armed         <= 4'd0;
                                z_lane_launched      <= 4'd0;
                                z_done_latched       <= 4'd0;
                                z_out_len_latched[0] <= 16'd0;
                                z_out_len_latched[1] <= 16'd0;
                                z_out_len_latched[2] <= 16'd0;
                                z_out_len_latched[3] <= 16'd0;
                                z_lane_iter          <= 3'd0;
                                state                <= S_ZL_NEXT;
                            end
                        end

                        CMD_ZSTD_SHA_BATCH: begin
                            if (zf_args_bad || !sha_active || (USE_SDRAM_CHAINS && !sdram_ready && (cur_arg0[23:20] != 4'd0))) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else begin
                                zf_slot_count        <= cur_arg0[18:16];
                                z_lane_mask          <= cur_arg0[23:20];
                                z_high_comp          <= cur_arg0[28];
                                lane_in_len[0]       <= cur_arg0[14:0];
                                lane_in_len[1]       <= cur_arg0[14:0];
                                lane_in_len[2]       <= cur_arg0[14:0];
                                lane_in_len[3]       <= cur_arg0[14:0];
                                zf_ecc_masks[0]      <= cur_arg1[7:0];
                                zf_ecc_masks[1]      <= cur_arg1[15:8];
                                zf_ecc_masks[2]      <= cur_arg1[23:16];
                                zf_ecc_masks[3]      <= cur_arg1[31:24];
                                z_lane_armed         <= 4'd0;
                                z_lane_launched      <= 4'd0;
                                z_done_latched       <= 4'd0;
                                z_out_len_latched[0] <= 16'd0;
                                z_out_len_latched[1] <= 16'd0;
                                z_out_len_latched[2] <= 16'd0;
                                z_out_len_latched[3] <= 16'd0;
                                sh_crc_res[0]        <= 16'd0;
                                sh_crc_res[1]        <= 16'd0;
                                sh_crc_res[2]        <= 16'd0;
                                sh_crc_res[3]        <= 16'd0;
                                has_resp_val1        <= 1'b1;
                                z_lane_iter          <= 3'd0;
                                crc_init             <= 1'b1;
                                state                <= S_ZF_NEXT;
                            end
                        end

                        CMD_SHA1_INIT: begin
                            sha_start      <= 1'b1;
                            sha_active     <= 1'b1;
                            zf_sha_blk_cnt <= 6'd0;
                            state          <= S_WR_RESP;
                        end

                        CMD_SHA1_UPDATE: begin
                            if (!sha_active || cur_arg0[31:0] > 32'd81920) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else begin
                                xfer_rem_bytes   <= cur_arg0[16:0];
                                sh_do_finish     <= cur_arg0[32];
                                sh_do_crc16      <= cur_arg0[33];
                                sh_crc_hunkbytes <= cur_arg1[15:0];
                                sh_crc_byte_cnt  <= 16'd0;
                                sh_crc_slot      <= 2'd0;
                                sh_crc_res[0]    <= 16'd0;
                                sh_crc_res[1]    <= 16'd0;
                                sh_crc_res[2]    <= 16'd0;
                                sh_crc_res[3]    <= 16'd0;
                                crc_init         <= 1'b1;
                                ddr_word_ptr     <= WORD_SHA_BASE;
                                if (cur_arg0[16:0] == 17'd0) begin
                                    state <= cur_arg0[32] ? S_SH_FIN_WAIT_RDY : S_WR_RESP;
                                end else begin
                                    state <= S_SH_BURST_REQ;
                                end
                            end
                        end

                        CMD_SHA1_FINAL: begin
                            if (!sha_active) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else begin
                                sh_do_finish <= 1'b1;
                                sh_do_crc16  <= 1'b0;
                                state        <= S_SH_FIN_WAIT_RDY;
                            end
                        end

                        CMD_VIDEO_WRITE: begin
                            if (cur_arg0[15:0] == 16'd0) begin
                                video_active <= 1'b0;
                                resp_val0    <= 64'd0;
                                state        <= S_WR_RESP;
                            end else if (cur_arg0[15:0] > 16'd600) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else begin
                                vid_words_rem <= cur_arg0[9:0];
                                vid_wr_ptr    <= 10'd0;
                                ddr_word_ptr  <= WORD_VID_BASE;
                                state         <= S_VID_BURST_REQ;
                            end
                        end

                        CMD_READ_OSD: begin
                            resp_val0        <= {4'd0, osd_sync2[31:16], osd_trig_extract, osd_trig_cancel,
                                                 joy_edge, joy_sync2, osd_trig_conv, osd_trig_rip, osd_sync2[15:0]};
                            osd_trig_rip     <= 1'b0;
                            osd_trig_conv    <= 1'b0;
                            osd_trig_cancel  <= 1'b0;
                            osd_trig_extract <= 1'b0;
                            joy_edge         <= (joy_sync2 & ~joy_prev);
                            state            <= S_WR_RESP;
                        end

                        CMD_WRITE_OSD: begin
                            osd_set_val   <= cur_arg0[31:0] & 32'h3FDF_AEFE;
                            osd_set_tgl   <= ~osd_set_tgl;
                            resp_val0     <= {32'd0, cur_arg0[31:0] & 32'h3FDF_AEFE};
                            state         <= S_WR_RESP;
                        end

                        CMD_FLAC_ENCODE: begin
                            if (cur_arg0[15:0] != 16'd1 && cur_arg0[15:0] != 16'd2) begin
                                resp_status <= STATUS_BAD_ARG;
                                state       <= S_WR_RESP;
                            end else if (cur_arg1[3:0] == 4'd0) begin
                                resp_val0 <= 64'd0;
                                state     <= S_WR_RESP;
                            end else begin
                                fl_num_frames         <= cur_arg0[1:0];
                                z_lane_mask           <= cur_arg1[3:0];
                                z_lane_iter           <= 3'd0;
                                fl_out_len_latched[0] <= 16'd0;
                                fl_out_len_latched[1] <= 16'd0;
                                fl_out_len_latched[2] <= 16'd0;
                                fl_out_len_latched[3] <= 16'd0;
                                state                 <= S_FL_NEXT;
                            end
                        end

                        default: begin
                            resp_status <= STATUS_BAD_OP;
                            state       <= S_WR_RESP;
                        end
                    endcase
                end

                // =============================================================
                // CMD_ZSTD_BATCH Phase A: DMA Read DDR3 -> Lane k + Staggered Start
                // =============================================================
                S_ZL_NEXT: begin
                    if (z_lane_iter >= 3'd4) begin
                        z_lane_iter <= 3'd0;
                        state       <= S_ZS_NEXT;
                    end else if (!z_lane_mask[z_lane_iter[1:0]]) begin
                        z_lane_iter <= z_lane_iter + 3'd1;
                    end else begin
                        z_cur_lane     <= z_lane_iter[1:0];
                        ddr_word_ptr   <= in_slot_base(z_lane_iter[1:0]);
                        xfer_rem_bytes <= {2'd0, lane_in_len[z_lane_iter[1:0]]};
                        lane_byte_ptr  <= 15'd0;
                        if (lane_in_len[z_lane_iter[1:0]] == 15'd0) begin
                            state <= S_ZL_LAUNCH;
                        end else begin
                            state <= S_ZL_BURST_REQ;
                        end
                    end
                end

                S_ZL_BURST_REQ: begin
                    if (!ddram_rd) begin
                        ddram_addr        <= ddr_word_ptr;
                        ddram_burstcnt    <= {4'd0, next_burst_words};
                        burst_n           <= next_burst_words;
                        cur_burst_bytes_7 <= next_burst_bytes_7;
                        ddram_rd          <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd  <= 1'b0;
                        burst_idx <= 4'd0;
                        state     <= S_ZL_BURST_CAP;
                    end
                end

                S_ZL_BURST_CAP: begin
                    if (ddram_dout_ready) begin
                        burst_buf[burst_idx[2:0]] <= ddram_dout;
                        if (burst_idx + 4'd1 == burst_n) begin
                            ddr_word_ptr  <= ddr_word_ptr + {25'd0, burst_n};
                            byte_in_burst <= 6'd0;
                            state         <= S_ZL_UNPACK;
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                        end
                    end
                end

                S_ZL_UNPACK: begin
                    lane_in_wr_en[z_cur_lane] <= 1'b1;
                    lane_in_wr_addr           <= lane_byte_ptr;
                    lane_in_wr_data           <= cur_burst_byte;
                    lane_byte_ptr             <= lane_byte_ptr + 15'd1;
                    xfer_rem_bytes            <= xfer_rem_bytes - 17'd1;

                    if ({1'b0, byte_in_burst} + 7'd1 >= cur_burst_bytes_7) begin
                        if (xfer_rem_bytes <= 17'd1) begin
                            state <= S_ZL_LAUNCH;
                        end else begin
                            state <= S_ZL_BURST_REQ;
                        end
                    end else begin
                        byte_in_burst <= byte_in_burst + 6'd1;
                    end
                end

                S_ZL_LAUNCH: begin
                    lane_start[z_cur_lane]   <= 1'b1;
                    z_lane_armed[z_cur_lane] <= 1'b1;
                    z_lane_iter              <= z_lane_iter + 3'd1;
                    state                    <= S_ZL_NEXT;
                end

                // =============================================================
                // CMD_ZSTD_BATCH Phase B: Wait Lane Done + Pack -> DDR3 Burst Write
                // =============================================================
                S_ZS_NEXT: begin
                    if (z_lane_iter >= 3'd4) begin
                        resp_val0 <= {
                            z_out_len_latched[3],
                            z_out_len_latched[2],
                            z_out_len_latched[1],
                            z_out_len_latched[0]
                        };
                        state <= S_WR_RESP;
                    end else if (!z_lane_mask[z_lane_iter[1:0]]) begin
                        z_lane_iter <= z_lane_iter + 3'd1;
                    end else begin
                        z_cur_lane <= z_lane_iter[1:0];
                        state      <= S_ZS_WAIT_DONE;
                    end
                end

                S_ZS_WAIT_DONE: begin
                    if (z_done_latched[z_cur_lane]) begin
                        ddr_word_ptr     <= out_slot_base(z_cur_lane);
                        xfer_rem_bytes   <= {1'b0, z_out_len_latched[z_cur_lane]};
                        lane_byte_ptr    <= 15'd0;
                        lane_out_rd_addr <= 15'd0;
                        pack_word        <= 64'd0;
                        pack_byte_pos    <= 3'd0;
                        pack_word_cnt    <= 4'd0;
                        if (z_out_len_latched[z_cur_lane] == 16'd0) begin
                            z_lane_iter <= z_lane_iter + 3'd1;
                            state       <= S_ZS_NEXT;
                        end else begin
                            state <= S_ZS_PACK_RD;
                        end
                    end
                end

                S_ZS_PACK_RD: begin
                    // 1-cycle synchronous read latency from lane out_mem
                    lane_out_rd_addr <= lane_byte_ptr + 15'd1;
                    state            <= S_ZS_PACK;
                end

                S_ZS_PACK: begin
                    // Latch current byte into pack_word while pipelining next read addr
                    if (xfer_rem_bytes == 17'd1) begin
                        // Final byte of this lane's output
                        burst_buf[pack_word_cnt[2:0]] <= put_byte_le64(pack_word, pack_byte_pos, sel_lane_out_byte);
                        burst_n                       <= pack_word_cnt + 4'd1;
                        xfer_rem_bytes                <= 17'd0;
                        burst_idx                     <= 4'd0;
                        state                         <= S_ZS_BURST_WR;
                    end else if (pack_byte_pos == 3'd7) begin
                        // Completed a 64-bit word
                        burst_buf[pack_word_cnt[2:0]] <= put_byte_le64(pack_word, 3'd7, sel_lane_out_byte);
                        pack_word                     <= 64'd0;
                        pack_byte_pos                 <= 3'd0;
                        lane_byte_ptr                 <= lane_byte_ptr + 15'd1;
                        xfer_rem_bytes                <= xfer_rem_bytes - 17'd1;
                        if (pack_word_cnt == 4'd7) begin
                            // Filled all 8 words (64 bytes) -> flush DDR3 write burst!
                            burst_n   <= 4'd8;
                            burst_idx <= 4'd0;
                            state     <= S_ZS_BURST_WR;
                        end else begin
                            pack_word_cnt    <= pack_word_cnt + 4'd1;
                            lane_out_rd_addr <= lane_byte_ptr + 15'd2;
                        end
                    end else begin
                        pack_word        <= put_byte_le64(pack_word, pack_byte_pos, sel_lane_out_byte);
                        pack_byte_pos    <= pack_byte_pos + 3'd1;
                        lane_byte_ptr    <= lane_byte_ptr + 15'd1;
                        lane_out_rd_addr <= lane_byte_ptr + 15'd2;
                        xfer_rem_bytes   <= xfer_rem_bytes - 17'd1;
                    end
                end

                S_ZS_BURST_WR: begin
                    if (!ddram_we) begin
                        ddram_addr     <= ddr_word_ptr;
                        ddram_burstcnt <= {4'd0, burst_n};
                        ddram_din      <= burst_buf[0];
                        burst_idx      <= 4'd0;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        if (burst_idx + 4'd1 == burst_n) begin
                            ddram_we      <= 1'b0;
                            ddr_word_ptr  <= ddr_word_ptr + {25'd0, burst_n};
                            pack_word     <= 64'd0;
                            pack_byte_pos <= 3'd0;
                            pack_word_cnt <= 4'd0;
                            if (xfer_rem_bytes == 17'd0) begin
                                z_lane_iter <= z_lane_iter + 3'd1;
                                state       <= S_ZS_NEXT;
                            end else begin
                                lane_out_rd_addr <= lane_byte_ptr;
                                state            <= S_ZS_PACK_RD;
                            end
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                            ddram_din <= burst_buf[burst_idx[2:0] + 3'd1];
                        end
                    end
                end

                // =============================================================
                // CMD_SHA1_UPDATE / FINAL: Streaming DMA -> sha1_stream + crc16
                // =============================================================
                S_SH_BURST_REQ: begin
                    if (!ddram_rd) begin
                        ddram_addr        <= ddr_word_ptr;
                        ddram_burstcnt    <= {4'd0, next_burst_words};
                        burst_n           <= next_burst_words;
                        cur_burst_bytes_7 <= next_burst_bytes_7;
                        ddram_rd          <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd  <= 1'b0;
                        burst_idx <= 4'd0;
                        state     <= S_SH_BURST_CAP;
                    end
                end

                S_SH_BURST_CAP: begin
                    if (ddram_dout_ready) begin
                        burst_buf[burst_idx[2:0]] <= ddram_dout;
                        if (burst_idx + 4'd1 == burst_n) begin
                            ddr_word_ptr  <= ddr_word_ptr + {25'd0, burst_n};
                            byte_in_burst <= 6'd0;
                            state         <= S_SH_FEED;
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                        end
                    end
                end

                S_SH_FEED: begin
                    if (sha_in_ready && !zf_sha_pause) begin
                        sha_in_valid   <= 1'b1;
                        sha_in_data    <= cur_burst_byte;
                        crc_in_valid   <= 1'b1;
                        crc_in_data    <= cur_burst_byte;
                        zf_sha_blk_cnt <= zf_sha_blk_cnt + 6'd1;
                        if (zf_sha_blk_cnt == 6'd63) zf_sha_pause <= 1'b1;

                        xfer_rem_bytes <= xfer_rem_bytes - 17'd1;

                        if (sh_do_crc16 && (sh_crc_hunkbytes != 16'd0) &&
                            (sh_crc_byte_cnt + 16'd1 == sh_crc_hunkbytes)) begin
                            // Reached hunk boundary: capture CRC on next cycle
                            sh_crc_byte_cnt <= 16'd0;
                            if ({1'b0, byte_in_burst} + 7'd1 < cur_burst_bytes_7) begin
                                byte_in_burst <= byte_in_burst + 6'd1;
                                burst_bytes   <= 6'd1; // flag: more bytes in current burst
                            end else begin
                                burst_bytes   <= 6'd0; // flag: current burst finished
                            end
                            state <= S_SH_CRC_WAIT;
                        end else begin
                            sh_crc_byte_cnt <= sh_crc_byte_cnt + 16'd1;
                            if ({1'b0, byte_in_burst} + 7'd1 >= cur_burst_bytes_7) begin
                                if (xfer_rem_bytes <= 17'd1) begin
                                    if (sh_do_finish) begin
                                        state <= S_SH_FIN_SYNC;
                                    end else begin
                                        resp_val0 <= {sh_crc_res[3], sh_crc_res[2], sh_crc_res[1], sh_crc_res[0]};
                                        state     <= S_WR_RESP;
                                    end
                                end else begin
                                    state <= S_SH_BURST_REQ;
                                end
                            end else begin
                                byte_in_burst <= byte_in_burst + 6'd1;
                            end
                        end
                    end
                end

                S_SH_CRC_WAIT: begin
                    // Wait 1 cycle for registered crc_in_valid to clock final byte into u_crc16
                    state <= S_SH_CRC_CAP;
                end

                S_SH_CRC_CAP: begin
                    sh_crc_res[sh_crc_slot] <= crc_val;
                    sh_crc_slot             <= sh_crc_slot + 2'd1;
                    crc_init                <= 1'b1;
                    if (xfer_rem_bytes == 17'd0) begin
                        if (sh_do_finish) begin
                            state <= S_SH_FIN_WAIT_RDY;
                        end else begin
                            // Note: include just-captured crc_val for current sh_crc_slot!
                            case (sh_crc_slot)
                                2'd0: resp_val0 <= {sh_crc_res[3], sh_crc_res[2], sh_crc_res[1], crc_val};
                                2'd1: resp_val0 <= {sh_crc_res[3], sh_crc_res[2], crc_val, sh_crc_res[0]};
                                2'd2: resp_val0 <= {sh_crc_res[3], crc_val, sh_crc_res[1], sh_crc_res[0]};
                                2'd3: resp_val0 <= {crc_val, sh_crc_res[2], sh_crc_res[1], sh_crc_res[0]};
                            endcase
                            state <= S_WR_RESP;
                        end
                    end else if (burst_bytes != 6'd0) begin
                        state <= S_SH_FEED;
                    end else begin
                        state <= S_SH_BURST_REQ;
                    end
                end

                S_SH_FIN_SYNC: begin
                    // Wait 1 cycle for registered final sha_in_valid byte to update sha_in_ready
                    state <= S_SH_FIN_WAIT_RDY;
                end

                S_SH_FIN_WAIT_RDY: begin
                    if (sha_in_ready) begin
                        sha_finish <= 1'b1;
                        sha_active <= 1'b0;
                        state      <= S_SH_FIN_WAIT;
                    end
                end

                S_SH_FIN_WAIT: begin
                    if (sha_done) begin
                        sh_digest_step <= 2'd0;
                        resp_val0      <= {sh_crc_res[3], sh_crc_res[2], sh_crc_res[1], sh_crc_res[0]};
                        state          <= S_SH_WR_DIGEST;
                    end
                end

                S_SH_WR_DIGEST: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        case (sh_digest_step)
                            2'd0: begin
                                ddram_addr <= MAILBOX_WORD_BASE + 29'd6;
                                ddram_din  <= sha_digest[159:96]; // {h0, h1}
                            end
                            2'd1: begin
                                ddram_addr <= MAILBOX_WORD_BASE + 29'd7;
                                ddram_din  <= sha_digest[95:32];  // {h2, h3}
                            end
                            default: begin
                                ddram_addr <= MAILBOX_WORD_BASE + 29'd8;
                                ddram_din  <= {sha_digest[31:0], 32'd0}; // {h4, 0}
                            end
                        endcase
                        ddram_we <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        if (sh_digest_step == 2'd2) begin
                            state <= S_WR_RESP;
                        end else begin
                            sh_digest_step <= sh_digest_step + 2'd1;
                        end
                    end
                end

                // =============================================================
                // CMD_VIDEO_WRITE: Burst DMA +0x45000 -> Dual-Clock Text VRAM
                // =============================================================
                S_VID_BURST_REQ: begin
                    if (!ddram_rd) begin
                        burst_n        <= vid_bcnt;
                        burst_idx      <= 4'd0;
                        ddram_addr     <= ddr_word_ptr;
                        ddram_burstcnt <= {4'd0, vid_bcnt};
                        ddram_rd       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd     <= 1'b0;
                        ddr_word_ptr <= ddr_word_ptr + {25'd0, burst_n};
                        state        <= S_VID_BURST_CAP;
                    end
                end

                S_VID_BURST_CAP: begin
                    if (ddram_dout_ready) begin
                        vram_wr_en   <= 1'b1;
                        vram_wr_addr <= vid_wr_ptr;
                        vram_wr_data <= ddram_dout;
                        vid_wr_ptr   <= vid_wr_ptr + 10'd1;
                        if (burst_idx + 4'd1 >= burst_n) begin
                            if (vid_words_rem <= {6'd0, burst_n}) begin
                                vid_words_rem <= 10'd0;
                                video_active  <= 1'b1;
                                resp_val0     <= {54'd0, vid_wr_ptr + 10'd1};
                                state         <= S_WR_RESP;
                            end else begin
                                vid_words_rem <= vid_words_rem - {6'd0, burst_n};
                                state         <= S_VID_BURST_REQ;
                            end
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                        end
                    end
                end

                // =============================================================
                // CMD_FLAC_ENCODE: Hardware FLAC Batch (1..4 audio hunks)
                // =============================================================
                S_FL_NEXT: begin
                    if (z_lane_iter == 3'd4) begin
                        resp_val0 <= {fl_out_len_latched[3], fl_out_len_latched[2],
                                      fl_out_len_latched[1], fl_out_len_latched[0]};
                        state     <= S_WR_RESP;
                    end else if (!z_lane_mask[z_lane_iter[1:0]]) begin
                        z_lane_iter <= z_lane_iter + 3'd1;
                    end else begin
                        z_cur_lane        <= z_lane_iter[1:0];
                        fl_frame_idx      <= 2'd0;
                        fl_sample_ptr     <= 12'd0;
                        fl_slot_out_bytes <= 16'd0;
                        fl_in_ddr_ptr     <= in_slot_base(z_lane_iter[1:0]);
                        fl_out_ddr_ptr    <= out_slot_base(z_lane_iter[1:0]);
                        pack_word         <= 64'd0;
                        pack_byte_pos     <= 3'd0;
                        pack_word_cnt     <= 4'd0;
                        fl_slot_finishing <= 1'b0;
                        state             <= S_FL_RD_REQ;
                    end
                end

                // Burst-read 8 words (64 B = 16 stereo samples; 147 bursts = 2,352 samples exact!)
                S_FL_RD_REQ: begin
                    if (!ddram_rd) begin
                        burst_n        <= 4'd8;
                        burst_idx      <= 4'd0;
                        ddram_addr     <= fl_in_ddr_ptr;
                        ddram_burstcnt <= 8'd8;
                        ddram_rd       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd      <= 1'b0;
                        fl_in_ddr_ptr <= fl_in_ddr_ptr + 29'd8;
                        state         <= S_FL_RD_CAP;
                    end
                end

                S_FL_RD_CAP: begin
                    if (ddram_dout_ready) begin
                        burst_buf[burst_idx[2:0]] <= ddram_dout;
                        if (burst_idx + 4'd1 >= burst_n) begin
                            fl_unpack_idx <= 4'd0;
                            state         <= S_FL_UNPACK;
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                        end
                    end
                end

                // Unpack 16 big-endian stereo samples from 8 DDR3 words into flac_enc BRAM
                S_FL_UNPACK: begin
                    logic [63:0] fw;
                    logic [31:0] sw;
                    fw = burst_buf[fl_unpack_idx[3:1]];
                    if (!fl_unpack_idx[0]) begin
                        // Bytes 0..3 -> {L_hi=b0, L_lo=b1, R_hi=b2, R_lo=b3}
                        sw = {fw[7:0], fw[15:8], fw[23:16], fw[31:24]};
                    end else begin
                        // Bytes 4..7 -> {L_hi=b4, L_lo=b5, R_hi=b6, R_lo=b7}
                        sw = {fw[39:32], fw[47:40], fw[55:48], fw[63:56]};
                    end

                    fl_in_wr_en   <= 1'b1;
                    fl_in_wr_addr <= fl_sample_ptr;
                    fl_in_wr_data <= sw;

                    if (fl_sample_ptr == 12'd2351) begin
                        fl_start       <= 1'b1;
                        fl_frame_num   <= {6'd0, fl_frame_idx};
                        fl_launch_pipe <= 2'b00;
                        state          <= S_FL_WAIT_DONE;
                    end else begin
                        fl_sample_ptr <= fl_sample_ptr + 12'd1;
                        if (fl_unpack_idx == 4'd15) begin
                            state <= S_FL_RD_REQ;
                        end else begin
                            fl_unpack_idx <= fl_unpack_idx + 4'd1;
                        end
                    end
                end

                S_FL_WAIT_DONE: begin
                    // Wait until fl_start has propagated & cleared old fl_done (2 cycles)
                    if (fl_launch_pipe == 2'b00 && !fl_start && fl_done && !fl_busy) begin
                        fl_frame_bytes    <= fl_out_len;
                        fl_rd_ptr         <= 14'd0;
                        fl_out_rd_addr    <= 14'd0;
                        fl_slot_out_bytes <= fl_slot_out_bytes + {2'd0, fl_out_len};
                        state             <= S_FL_PACK_RD;
                    end
                end

                S_FL_PACK_RD: begin
                    // 1-cycle synchronous read latency for flac_enc.out_ram
                    state <= S_FL_PACK;
                end

                // Pack encoded FLAC bytes seamlessly across Frame 0 -> Frame 1 into 64-bit DDR3 bursts
                S_FL_PACK: begin
                    logic [63:0] next_pw;
                    next_pw = pack_word | ({56'd0, fl_out_rd_data} << ({3'd0, pack_byte_pos} << 3));

                    if (fl_rd_ptr + 14'd1 >= fl_frame_bytes) begin
                        // End of current FLAC frame!
                        if (fl_frame_idx + 2'd1 < fl_num_frames) begin
                            // More frames in this hunk: keep partial pack_word intact,
                            // and flush any complete words in burst_buf[] before S_FL_RD_CAP reuses it!
                            fl_frame_idx  <= fl_frame_idx + 2'd1;
                            fl_sample_ptr <= 12'd0;
                            if (pack_byte_pos == 3'd7) begin
                                burst_buf[pack_word_cnt[2:0]] <= next_pw;
                                pack_word     <= 64'd0;
                                pack_byte_pos <= 3'd0;
                                burst_n       <= pack_word_cnt + 4'd1;
                                burst_idx     <= 4'd0;
                                pack_word_cnt <= 4'd0;
                                state         <= S_FL_BURST_WR;
                            end else begin
                                pack_word     <= next_pw;
                                pack_byte_pos <= pack_byte_pos + 3'd1;
                                if (pack_word_cnt > 4'd0) begin
                                    burst_n       <= pack_word_cnt;
                                    burst_idx     <= 4'd0;
                                    pack_word_cnt <= 4'd0;
                                    state         <= S_FL_BURST_WR;
                                end else begin
                                    state <= S_FL_RD_REQ;
                                end
                            end
                        end else begin
                            // Final byte of final frame in this slot: flush partial word + burst!
                            burst_buf[pack_word_cnt[2:0]] <= next_pw;
                            burst_n           <= pack_word_cnt + 4'd1;
                            burst_idx         <= 4'd0;
                            pack_word         <= 64'd0;
                            pack_byte_pos     <= 3'd0;
                            pack_word_cnt     <= 4'd0;
                            fl_slot_finishing <= 1'b1;
                            state             <= S_FL_BURST_WR;
                        end
                    end else begin
                        fl_rd_ptr      <= fl_rd_ptr + 14'd1;
                        fl_out_rd_addr <= fl_rd_ptr + 14'd1;
                        if (pack_byte_pos == 3'd7) begin
                            burst_buf[pack_word_cnt[2:0]] <= next_pw;
                            pack_word     <= 64'd0;
                            pack_byte_pos <= 3'd0;
                            if (pack_word_cnt == 4'd7) begin
                                burst_n       <= 4'd8;
                                burst_idx     <= 4'd0;
                                pack_word_cnt <= 4'd0;
                                state         <= S_FL_BURST_WR;
                            end else begin
                                pack_word_cnt <= pack_word_cnt + 4'd1;
                                state         <= S_FL_PACK_RD;
                            end
                        end else begin
                            pack_word     <= next_pw;
                            pack_byte_pos <= pack_byte_pos + 3'd1;
                            state         <= S_FL_PACK_RD;
                        end
                    end
                end

                S_FL_BURST_WR: begin
                    if (!ddram_we) begin
                        ddram_addr     <= fl_out_ddr_ptr;
                        ddram_burstcnt <= {4'd0, burst_n};
                        ddram_din      <= burst_buf[0];
                        ddram_we       <= 1'b1;
                        burst_idx      <= 4'd0;
                    end else if (!ddram_busy) begin
                        if (burst_idx + 4'd1 >= burst_n) begin
                            ddram_we       <= 1'b0;
                            fl_out_ddr_ptr <= fl_out_ddr_ptr + {25'd0, burst_n};
                            if (fl_slot_finishing) begin
                                fl_out_len_latched[z_cur_lane] <= fl_slot_out_bytes;
                                z_lane_iter                    <= z_lane_iter + 3'd1;
                                state                          <= S_FL_NEXT;
                            end else if (fl_sample_ptr == 12'd0 && fl_rd_ptr + 14'd1 >= fl_frame_bytes) begin
                                // Finished flushing an exact-8-word boundary right between Frame 0 and Frame 1
                                state <= S_FL_RD_REQ;
                            end else begin
                                state <= S_FL_PACK_RD;
                            end
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                            ddram_din <= burst_buf[burst_idx[2:0] + 3'd1];
                        end
                    end
                end

                // =============================================================
                // CMD_ZSTD_SHA_BATCH (v1.6): Single-Pass SHA-1 + CRC-16 +
                // On-the-Fly ECC-Zero + Parallel Zstd Launch
                // =============================================================
                S_ZF_NEXT: begin
                    if (z_lane_iter >= zf_slot_count) begin
                        resp_val1   <= {sh_crc_res[3], sh_crc_res[2], sh_crc_res[1], sh_crc_res[0]};
                        z_lane_iter <= 3'd0;
                        state       <= S_ZS_NEXT;
                    end else begin
                        z_cur_lane     <= z_lane_iter[1:0];
                        ddr_word_ptr   <= in_slot_base(z_lane_iter[1:0]);
                        xfer_rem_bytes <= {2'd0, lane_in_len[z_lane_iter[1:0]]};
                        lane_byte_ptr  <= 15'd0;
                        zf_sec_byte    <= 12'd0;
                        zf_frame_idx   <= 3'd0;
                        crc_init       <= 1'b1;
                        state          <= S_ZF_BURST_REQ;
                    end
                end

                S_ZF_BURST_REQ: begin
                    if (!ddram_rd) begin
                        ddram_addr        <= ddr_word_ptr;
                        ddram_burstcnt    <= {4'd0, next_burst_words};
                        burst_n           <= next_burst_words;
                        cur_burst_bytes_7 <= next_burst_bytes_7;
                        ddram_rd          <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_rd  <= 1'b0;
                        burst_idx <= 4'd0;
                        state     <= S_ZF_BURST_CAP;
                    end
                end

                S_ZF_BURST_CAP: begin
                    if (ddram_dout_ready) begin
                        burst_buf[burst_idx[2:0]] <= ddram_dout;
                        if (burst_idx + 4'd1 == burst_n) begin
                            ddr_word_ptr  <= ddr_word_ptr + {25'd0, burst_n};
                            byte_in_burst <= 6'd0;
                            state         <= S_ZF_UNPACK;
                        end else begin
                            burst_idx <= burst_idx + 4'd1;
                        end
                    end
                end

                S_ZF_UNPACK: begin
                    if (sha_in_ready && !zf_sha_pause) begin
                        sha_in_valid   <= 1'b1;
                        sha_in_data    <= cur_burst_byte;
                        crc_in_valid   <= 1'b1;
                        crc_in_data    <= cur_burst_byte;
                        zf_sha_blk_cnt <= zf_sha_blk_cnt + 6'd1;
                        if (zf_sha_blk_cnt == 6'd63) zf_sha_pause <= 1'b1;

                        if (z_lane_mask[z_cur_lane]) begin
                            lane_in_wr_en[z_cur_lane] <= 1'b1;
                            lane_in_wr_addr           <= lane_byte_ptr;
                            lane_in_wr_data           <= zf_ecc_zero ? 8'h00 : cur_burst_byte;
                        end

                        lane_byte_ptr  <= lane_byte_ptr + 15'd1;
                        xfer_rem_bytes <= xfer_rem_bytes - 17'd1;

                        if (zf_sec_byte == 12'd2351) begin
                            if ({1'b0, byte_in_burst} + 7'd1 < cur_burst_bytes_7) begin
                                byte_in_burst <= byte_in_burst + 6'd1;
                                burst_bytes   <= 6'd1;
                            end else begin
                                burst_bytes   <= 6'd0;
                            end
                            zf_sec_byte <= 12'd0;
                            zf_sub_rem  <= 7'd96;
                            state       <= S_ZF_SUBZERO;
                        end else begin
                            zf_sec_byte <= zf_sec_byte + 12'd1;
                            if ({1'b0, byte_in_burst} + 7'd1 >= cur_burst_bytes_7) begin
                                state <= S_ZF_BURST_REQ;
                            end else begin
                                byte_in_burst <= byte_in_burst + 6'd1;
                            end
                        end
                    end
                end

                S_ZF_SUBZERO: begin
                    if (sha_in_ready && !zf_sha_pause) begin
                        sha_in_valid   <= 1'b1;
                        sha_in_data    <= 8'h00;
                        crc_in_valid   <= 1'b1;
                        crc_in_data    <= 8'h00;
                        zf_sha_blk_cnt <= zf_sha_blk_cnt + 6'd1;
                        if (zf_sha_blk_cnt == 6'd63) zf_sha_pause <= 1'b1;
                        if (zf_sub_rem == 7'd1) begin
                            zf_sub_rem   <= 7'd0;
                            zf_frame_idx <= zf_frame_idx + 3'd1;
                            if (xfer_rem_bytes == 17'd0) begin
                                state <= S_ZF_CRC_WAIT;
                            end else if (burst_bytes != 6'd0) begin
                                state <= S_ZF_UNPACK;
                            end else begin
                                state <= S_ZF_BURST_REQ;
                            end
                        end else begin
                            zf_sub_rem <= zf_sub_rem - 7'd1;
                        end
                    end
                end

                S_ZF_CRC_WAIT: begin
                    state <= S_ZF_CRC_CAP;
                end

                S_ZF_CRC_CAP: begin
                    sh_crc_res[z_cur_lane] <= crc_val;
                    crc_init               <= 1'b1;
                    if (z_lane_mask[z_cur_lane]) begin
                        lane_start[z_cur_lane]   <= 1'b1;
                        z_lane_armed[z_cur_lane] <= 1'b1;
                    end
                    z_lane_iter <= z_lane_iter + 3'd1;
                    state       <= S_ZF_NEXT;
                end

                // =============================================================
                // Completion: write Word 5 (resp_val0) & optional Word 10
                // (resp_val1) BEFORE Word 4 (ack_seq)
                // =============================================================
                S_WR_RESP: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd5;
                        ddram_din      <= resp_val0;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        state    <= has_resp_val1 ? S_WR_RESP1 : S_WR_ACK;
                    end
                end

                S_WR_RESP1: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd10;
                        ddram_din      <= resp_val1;
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we <= 1'b0;
                        state    <= S_WR_ACK;
                    end
                end

                S_WR_ACK: begin
                    if (!ddram_we) begin
                        ddram_burstcnt <= 8'd1;
                        ddram_addr     <= MAILBOX_WORD_BASE + 29'd4;
                        ddram_din      <= {cur_cmd_seq, resp_status};
                        ddram_we       <= 1'b1;
                    end else if (!ddram_busy) begin
                        ddram_we     <= 1'b0;
                        last_cmd_seq <= cur_cmd_seq;
                        state        <= S_IDLE;
                    end
                end

                default: state <= S_IDLE;
            endcase
        end
    end

endmodule
