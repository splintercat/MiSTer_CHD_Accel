// =============================================================================
// tb_accel_dma.cpp — Verilator System Testbench for 4-Lane chd_accel_dma.sv
// Simulates MiSTer's 64-bit Avalon-MM DDR3 (with burst reads/writes, latency,
// and random waitrequest stalls) and verifies ZSTD_BATCH + SHA1 + CRC16
// bit-exact against libzstd 1.5.7 and software SHA-1/CRC-16.
// =============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

#define DR_FLAC_IMPLEMENTATION
#include "dr_libs/dr_flac.h"

#include "Vchd_accel_dma.h"
#include "verilated.h"
#include "zstd.h"
#include "../sw/src/sha1.h"

static constexpr uint32_t MAILBOX_WORD_BASE = 0x06000000U;
static constexpr uint32_t DDR_WIN_WORDS     = 40960U; // 320 KiB window

static constexpr uint32_t WORD_IN_BASE      = 512U;
static constexpr uint32_t WORD_OUT_BASE     = 12800U;
static constexpr uint32_t WORD_SLOT_STEP    = 3072U;
static constexpr uint32_t WORD_SHA_BASE     = 25088U;
static constexpr uint32_t WORD_VID_BASE     = 35328U;

static constexpr uint32_t CMD_PING_XOR      = 0x00000001U;
static constexpr uint32_t CMD_ADD_ONE       = 0x00000002U;
static constexpr uint32_t CMD_ZSTD_BATCH     = 0x00000010U;
static constexpr uint32_t CMD_ZSTD_SHA_BATCH = 0x00000011U;
static constexpr uint32_t CMD_SHA1_INIT      = 0x00000020U;
static constexpr uint32_t CMD_SHA1_UPDATE   = 0x00000021U;
static constexpr uint32_t CMD_SHA1_FINAL    = 0x00000022U;
static constexpr uint32_t CMD_VIDEO_WRITE   = 0x00000030U;
static constexpr uint32_t CMD_READ_OSD      = 0x00000031U;
static constexpr uint32_t CMD_WRITE_OSD     = 0x00000032U;
static constexpr uint32_t CMD_FLAC_ENCODE   = 0x00000040U;

struct PendingRead {
    uint64_t ready_cycle;
    uint64_t data;
};

struct DdrSim {
    std::vector<uint64_t> mem;
    std::vector<uint64_t> vram;
    std::deque<PendingRead> rd_q;
    uint64_t cyc = 0;

    // Active Avalon-MM write burst state
    bool     wr_active = false;
    uint32_t wr_addr   = 0;
    uint32_t wr_rem    = 0;

    DdrSim() : mem(DDR_WIN_WORDS, 0), vram(1024, 0) {}

    void write_bytes(uint32_t word_off, const uint8_t *src, size_t len) {
        size_t nwords = (len + 7) / 8;
        for (size_t w = 0; w < nwords; w++) {
            uint64_t v = 0;
            for (size_t b = 0; b < 8 && (w * 8 + b) < len; b++) {
                v |= ((uint64_t)src[w * 8 + b]) << (b * 8);
            }
            mem[word_off + w] = v;
        }
    }

    void read_bytes(uint32_t word_off, uint8_t *dst, size_t len) const {
        for (size_t i = 0; i < len; i++) {
            uint64_t v = mem[word_off + (i >> 3)];
            dst[i] = (uint8_t)((v >> ((i & 7) * 8)) & 0xFFU);
        }
    }

    void step(Vchd_accel_dma *dut) {
        // Periodic realistic waitrequest stall (~1 in 7 cycles)
        bool busy = ((cyc % 7) == 3);
        dut->ddram_busy = busy ? 1 : 0;

        // Drive read return if ready
        if (!rd_q.empty() && rd_q.front().ready_cycle <= cyc) {
            dut->ddram_dout       = rd_q.front().data;
            dut->ddram_dout_ready = 1;
            rd_q.pop_front();
        } else {
            dut->ddram_dout       = 0;
            dut->ddram_dout_ready = 0;
        }

        // Capture 80x30 HDMI Text VRAM writes on posedge
        if (dut->vram_wr_en && dut->vram_wr_addr < 1024) {
            vram[dut->vram_wr_addr] = dut->vram_wr_data;
        }

        // Evaluate combinational before clock edge
        dut->clk = 0;
        dut->eval();

        // Sample Avalon-MM master commands accepted on this posedge
        if (!busy) {
            if (dut->ddram_we) {
                uint32_t waddr;
                if (!wr_active) {
                    waddr = dut->ddram_addr - MAILBOX_WORD_BASE;
                    uint32_t bcnt = dut->ddram_burstcnt;
                    if (bcnt > 1) {
                        wr_active = true;
                        wr_addr   = waddr + 1;
                        wr_rem    = bcnt - 1;
                    }
                } else {
                    waddr = wr_addr++;
                    if (--wr_rem == 0) wr_active = false;
                }
                if (waddr < DDR_WIN_WORDS) {
                    mem[waddr] = dut->ddram_din;
                } else {
                    std::fprintf(stderr, "[DDR SIM ERR] Write out of bounds: 0x%08X\n", dut->ddram_addr);
                    std::exit(1);
                }
            } else if (dut->ddram_rd) {
                uint32_t base = dut->ddram_addr - MAILBOX_WORD_BASE;
                uint32_t bcnt = dut->ddram_burstcnt;
                uint64_t lat  = 16; // Realistic 16-cycle (160 ns) DDR3 read latency
                uint64_t start_c = cyc + lat;
                if (!rd_q.empty() && rd_q.back().ready_cycle >= start_c) {
                    start_c = rd_q.back().ready_cycle + 1;
                }
                for (uint32_t i = 0; i < bcnt; i++) {
                    uint64_t d = (base + i < DDR_WIN_WORDS) ? mem[base + i] : 0ULL;
                    rd_q.push_back({start_c + i, d});
                }
            }
        }

        dut->clk = 1;
        dut->eval();
        cyc++;
    }
};

static uint16_t ref_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static bool send_cmd(Vchd_accel_dma *dut, DdrSim &ddr,
                     uint32_t &seq, uint32_t opcode,
                     uint64_t arg0, uint64_t arg1,
                     uint32_t &status_out, uint64_t &resp_out,
                     uint64_t *cycles_out = nullptr) {
    uint64_t c0 = ddr.cyc;
    seq++;
    ddr.mem[3] = arg0;
    ddr.mem[9] = arg1;
    ddr.mem[2] = (((uint64_t)seq) << 32) | opcode;

    uint64_t timeout = 2000000ULL;
    while (timeout-- > 0) {
        ddr.step(dut);
        uint32_t ack = (uint32_t)(ddr.mem[4] >> 32);
        if (ack == seq) {
            status_out = (uint32_t)(ddr.mem[4] & 0xFFFFFFFFU);
            resp_out   = ddr.mem[5];
            if (cycles_out) *cycles_out = ddr.cyc - c0;
            return true;
        }
    }
    std::fprintf(stderr, "[FAIL] Command 0x%X seq=%u timed out!\n", opcode, seq);
    return false;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);

    Vchd_accel_dma *dut = new Vchd_accel_dma;
    DdrSim ddr;

    // Reset
    dut->reset = 1;
    dut->ddram_busy = 0;
    dut->ddram_dout = 0;
    dut->ddram_dout_ready = 0;
    dut->osd_status = 0;
    dut->joy_state = 0;
    for (int i = 0; i < 8; i++) ddr.step(dut);
    dut->reset = 0;

    // 1. Wait for startup MAGIC & verify ident word
    for (int i = 0; i < 1000; i++) {
        ddr.step(dut);
        if ((uint32_t)(ddr.mem[0] & 0xFFFFFFFFU) == 0x4348445AU && ddr.mem[1] > 0) break;
    }
    uint64_t ident = ddr.mem[0];
    uint32_t magic = (uint32_t)(ident & 0xFFFFFFFFU);
    uint8_t  caps  = (uint8_t)((ident >> 32) & 0xFF);
    uint8_t  lanes = (uint8_t)((ident >> 40) & 0xFF);
    uint8_t  vmin  = (uint8_t)((ident >> 48) & 0xFF);
    uint8_t  vmaj  = (uint8_t)((ident >> 56) & 0xFF);
    if (magic != 0x4348445AU || vmaj != 1 || vmin != 9 || lanes != 4 || caps != 0x7F) {
        std::fprintf(stderr, "[FAIL] Bad ident: 0x%016llX\n", (unsigned long long)ident);
        return 1;
    }
    std::printf("[PASS] Ident: MAGIC=0x%08X v%u.%u lanes=%u caps=0x%02X heartbeat=%llu\n",
                magic, vmaj, vmin, lanes, caps, (unsigned long long)ddr.mem[1]);

    // 2. Phase 0 backward-compat commands
    uint32_t seq = 0, st = 0;
    uint64_t resp = 0, cyc = 0;
    if (!send_cmd(dut, ddr, seq, CMD_PING_XOR, 0x123456789ABCDEF0ULL, 0, st, resp) ||
        st != 0 || resp != (0x123456789ABCDEF0ULL ^ 0xCAFEBABE4348445AULL)) {
        std::fprintf(stderr, "[FAIL] CMD_PING_XOR failed (st=%u resp=0x%llX)\n", st, (unsigned long long)resp);
        return 1;
    }
    if (!send_cmd(dut, ddr, seq, CMD_ADD_ONE, 0x00000000FFFFFFFFULL, 0, st, resp) ||
        st != 0 || resp != 0x0000000100000000ULL) {
        std::fprintf(stderr, "[FAIL] CMD_ADD_ONE failed\n");
        return 1;
    }
    std::printf("[PASS] Phase 0 backward-compatible PING_XOR & ADD_ONE\n");

    // 3. Hardware Streaming SHA-1 + 4-hunk simultaneous CCITT CRC-16 (78,336 + 1,000 bytes)
    {
        const size_t HUNKBYTES = 19584;
        std::vector<uint8_t> chunk1(4 * HUNKBYTES);
        std::vector<uint8_t> chunk2(1000);
        uint32_t rng = 0x11223344U;
        for (auto &b : chunk1) { rng = rng * 1664525U + 1013904223U; b = (uint8_t)(rng >> 24); }
        for (auto &b : chunk2) { rng = rng * 1664525U + 1013904223U; b = (uint8_t)(rng >> 24); }

        // Reference SHA-1 and 4x CRC-16
        sha1_ctx_t sctx;
        sha1_init(&sctx);
        sha1_update(&sctx, chunk1.data(), chunk1.size());
        sha1_update(&sctx, chunk2.data(), chunk2.size());
        uint8_t exp_sha[20];
        sha1_final(&sctx, exp_sha);

        uint16_t exp_crc[4];
        for (int h = 0; h < 4; h++) {
            exp_crc[h] = ref_crc16(chunk1.data() + h * HUNKBYTES, HUNKBYTES);
        }

        // Run on FPGA DMA
        if (!send_cmd(dut, ddr, seq, CMD_SHA1_INIT, 0, 0, st, resp) || st != 0) return 1;

        ddr.write_bytes(WORD_SHA_BASE, chunk1.data(), chunk1.size());
        uint64_t arg0_c1 = (uint64_t)chunk1.size() | (1ULL << 33); // do_crc16=1, do_finish=0
        if (!send_cmd(dut, ddr, seq, CMD_SHA1_UPDATE, arg0_c1, HUNKBYTES, st, resp, &cyc) || st != 0) return 1;

        for (int h = 0; h < 4; h++) {
            uint16_t got_c = (uint16_t)((resp >> (h * 16)) & 0xFFFFU);
            if (got_c != exp_crc[h]) {
                std::fprintf(stderr, "[FAIL] HW CRC16 hunk %d mismatch: got 0x%04X exp 0x%04X\n", h, got_c, exp_crc[h]);
                return 1;
            }
        }
        double sha_mbps = ((double)chunk1.size() / (double)cyc) * 100.0;

        ddr.write_bytes(WORD_SHA_BASE, chunk2.data(), chunk2.size());
        uint64_t arg0_c2 = (uint64_t)chunk2.size() | (1ULL << 32); // do_finish=1
        if (!send_cmd(dut, ddr, seq, CMD_SHA1_UPDATE, arg0_c2, 0, st, resp) || st != 0) return 1;

        // Read 160-bit digest from Words 6, 7, 8
        uint32_t hw_h[5] = {
            (uint32_t)(ddr.mem[6] >> 32), (uint32_t)(ddr.mem[6] & 0xFFFFFFFFU),
            (uint32_t)(ddr.mem[7] >> 32), (uint32_t)(ddr.mem[7] & 0xFFFFFFFFU),
            (uint32_t)(ddr.mem[8] >> 32)
        };
        uint8_t got_sha[20];
        for (int i = 0; i < 5; i++) {
            got_sha[i * 4 + 0] = (uint8_t)(hw_h[i] >> 24);
            got_sha[i * 4 + 1] = (uint8_t)(hw_h[i] >> 16);
            got_sha[i * 4 + 2] = (uint8_t)(hw_h[i] >> 8);
            got_sha[i * 4 + 3] = (uint8_t)(hw_h[i]);
        }
        if (std::memcmp(got_sha, exp_sha, 20) != 0) {
            std::fprintf(stderr, "[FAIL] HW SHA-1 digest mismatch!\n");
            return 1;
        }
        std::printf("[PASS] HW SHA-1 + 4x CRC-16 DMA (79,336 B across 2 updates): 4-hunk batch in %llu cyc (%.1f MB/s @ 100 MHz)\n",
                    (unsigned long long)cyc, sha_mbps);
    }

    // 4. 4-Lane Parallel ZSTD_BATCH (all 4 lanes active simultaneously!)
    {
        std::vector<uint8_t> in_bufs[4];
        // Lane 0: 18,816 B structured PSX-like data
        in_bufs[0].resize(18816);
        const char *p = "SUPERSTATION_ONE_MISTER_FPGA_CHD_ZSTD_HARDWARE_ACCELERATOR_PHASE3_";
        size_t pl = std::strlen(p);
        for (size_t i = 0; i < 18816; i++) in_bufs[0][i] = (uint8_t)p[(i + (i / 256) * 5) % pl];

        // Lane 1: 18,816 B mixed compressible + random assets
        in_bufs[1].resize(18816);
        uint32_t rng = 0xDEADBEEFU;
        std::vector<uint8_t> dict(512);
        for (auto &b : dict) { rng = rng * 1664525U + 1013904223U; b = (uint8_t)(rng >> 24); }
        for (size_t pos = 0; pos < 18816; ) {
            rng = rng * 1664525U + 1013904223U;
            if ((rng >> 24) < 120) {
                size_t off = (rng >> 8) & 255, n = 10 + ((rng >> 16) & 31);
                for (size_t k = 0; k < n && pos < 18816; k++) in_bufs[1][pos++] = dict[(off + k) & 511];
            } else {
                size_t n = 4 + ((rng >> 16) & 15);
                for (size_t k = 0; k < n && pos < 18816; k++) {
                    rng = rng * 1664525U + 1013904223U;
                    in_bufs[1][pos++] = (uint8_t)(rng >> 24);
                }
            }
        }

        // Lane 2: 18,816 B all-zero RLE fast-path
        in_bufs[2].assign(18816, 0x00);

        // Lane 3: 9,408 B pure incompressible random (Raw block fallback)
        in_bufs[3].resize(9408);
        for (auto &b : in_bufs[3]) { rng = rng * 1664525U + 1013904223U; b = (uint8_t)(rng >> 24); }

        for (int k = 0; k < 4; k++) {
            ddr.write_bytes(WORD_IN_BASE + k * WORD_SLOT_STEP, in_bufs[k].data(), in_bufs[k].size());
        }

        uint64_t arg0 = ((uint64_t)in_bufs[0].size() << 0)  |
                        ((uint64_t)in_bufs[1].size() << 16) |
                        ((uint64_t)in_bufs[2].size() << 32) |
                        ((uint64_t)in_bufs[3].size() << 48);
        if (!send_cmd(dut, ddr, seq, CMD_ZSTD_BATCH, arg0, 0x0F, st, resp, &cyc) || st != 0) {
            std::fprintf(stderr, "[FAIL] CMD_ZSTD_BATCH returned status=0x%X\n", st);
            return 1;
        }

        size_t total_in = 0, total_out = 0;
        for (int k = 0; k < 4; k++) {
            uint16_t olen = (uint16_t)((resp >> (k * 16)) & 0xFFFFU);
            total_in  += in_bufs[k].size();
            total_out += olen;
            std::vector<uint8_t> zframe(olen);
            ddr.read_bytes(WORD_OUT_BASE + k * WORD_SLOT_STEP, zframe.data(), olen);

            std::vector<uint8_t> dec(in_bufs[k].size() + 16);
            size_t dr = ZSTD_decompress(dec.data(), in_bufs[k].size(), zframe.data(), zframe.size());
            if (ZSTD_isError(dr) || dr != in_bufs[k].size() ||
                std::memcmp(dec.data(), in_bufs[k].data(), in_bufs[k].size()) != 0) {
                std::fprintf(stderr, "[FAIL] Lane %d libzstd decode error: %s (in=%zu out=%u)\n",
                             k, ZSTD_isError(dr) ? ZSTD_getErrorName(dr) : "content mismatch",
                             in_bufs[k].size(), olen);
                return 1;
            }
            std::printf("  Lane %d: %5zu B -> %5u B (%5.1f%%) [libzstd VERIFIED]\n",
                        k, in_bufs[k].size(), olen, 100.0 * olen / (double)in_bufs[k].size());
        }
        double mbps = ((double)total_in / (double)cyc) * 100.0;
        std::printf("[PASS] 4-Lane ZSTD_BATCH end-to-end DMA: %zu B -> %zu B in %llu cyc (%.1f MB/s @ 100 MHz!)\n",
                    total_in, total_out, (unsigned long long)cyc, mbps);
    }

    // 5. Partial lane mask test (only Lanes 0 & 2 active, with Lane 0 = 0 bytes)
    {
        std::vector<uint8_t> l2(500, 0x5A);
        ddr.write_bytes(WORD_IN_BASE + 2 * WORD_SLOT_STEP, l2.data(), l2.size());
        uint64_t arg0 = ((uint64_t)l2.size() << 32);
        if (!send_cmd(dut, ddr, seq, CMD_ZSTD_BATCH, arg0, 0x05, st, resp) || st != 0) return 1;
        uint16_t o0 = (uint16_t)(resp & 0xFFFFU);
        uint16_t o2 = (uint16_t)((resp >> 32) & 0xFFFFU);
        std::vector<uint8_t> z0(o0), z2(o2), d2(500);
        ddr.read_bytes(WORD_OUT_BASE + 0 * WORD_SLOT_STEP, z0.data(), o0);
        ddr.read_bytes(WORD_OUT_BASE + 2 * WORD_SLOT_STEP, z2.data(), o2);
        if (ZSTD_decompress(d2.data(), 0, z0.data(), z0.size()) != 0) return 1;
        if (ZSTD_decompress(d2.data(), 500, z2.data(), z2.size()) != 500 || d2 != l2) return 1;
        std::printf("[PASS] Partial lane_mask=0x05 (0B lane0=%uB, 500B RLE lane2=%uB)\n", o0, o2);
    }

    // 6. Test CMD_VIDEO_WRITE (600 x 64-bit words = 80x30 HDMI text VRAM) & CMD_READ_OSD
    {
        dut->osd_status = 0x002A; // Rip Drive=USB0, Audio=Zstd, Eject=On
        for (int w = 0; w < 600; w++) {
            ddr.mem[WORD_VID_BASE + w] = 0x0E0000410E000042ULL ^ ((uint64_t)w << 32) ^ (uint64_t)w;
        }
        if (!send_cmd(dut, ddr, seq, CMD_VIDEO_WRITE, 600, 0, st, resp, &cyc) || st != 0 || resp != 600) {
            std::fprintf(stderr, "[FAIL] CMD_VIDEO_WRITE failed: st=0x%X resp=%llu\n", st, (unsigned long long)resp);
            return 1;
        }
        if (!dut->video_active) {
            std::fprintf(stderr, "[FAIL] video_active did not assert after CMD_VIDEO_WRITE!\n");
            return 1;
        }
        for (int w = 0; w < 600; w++) {
            if (ddr.vram[w] != ddr.mem[WORD_VID_BASE + w]) {
                std::fprintf(stderr, "[FAIL] VRAM word %d mismatch: got 0x%016llX exp 0x%016llX\n",
                             w, (unsigned long long)ddr.vram[w], (unsigned long long)ddr.mem[WORD_VID_BASE + w]);
                return 1;
            }
        }
        std::printf("[PASS] CMD_VIDEO_WRITE (600 words / 80x30 HDMI VRAM) in %llu cyc (%.1f us @ 100 MHz)\n",
                    (unsigned long long)cyc, (double)cyc / 100.0);

        // Pulse status[8] (Start Rip), status[14] (Cancel Job), status[21] (Start Extract) & joy_state[4] (A),
        // hold status[29:16] = CompMode=3 (Hybrid, bits 24:22), ZstdLevel=12 (bits 29:25), Extract=0x15 (bits 20:16)
        // Upper 16 bits [31:16] = (12 << 9) | (3 << 6) | 0x15 = 0x18D5; with bit 21 trigger = 0x18F5
        dut->osd_status = 0x18F5412AU;
        dut->joy_state  = 0x014; // Down (bit 2) + A (bit 4)
        for (int i = 0; i < 6; i++) ddr.step(dut);
        dut->osd_status = 0x18D5002AU;
        dut->joy_state  = 0x004; // Release A, keep Down held
        for (int i = 0; i < 6; i++) ddr.step(dut);

        // Expected: osd[15:0]=0x002A, trigs=0x1 (bit 16), joy_live=0x004 (<<18), joy_edge=0x014 (<<30),
        //           trig_cancel=1 (bit 42), trig_extract=1 (bit 43), osd[31:16]=0x18D5 (<<44)
        uint64_t exp1 = 0x002AULL | (1ULL << 16) | (0x004ULL << 18) | (0x014ULL << 30)
                      | (1ULL << 42) | (1ULL << 43) | (0x18D5ULL << 44);
        if (!send_cmd(dut, ddr, seq, CMD_READ_OSD, 0, 0, st, resp) || st != 0 || resp != exp1) {
            std::fprintf(stderr, "[FAIL] CMD_READ_OSD latched trigger/pad mismatch: st=0x%X resp=0x%llX exp=0x%llX\n",
                         st, (unsigned long long)resp, (unsigned long long)exp1);
            return 1;
        }
        // Second read must show triggers & joy_edge auto-cleared while joy_live & osd[31:16] persist!
        uint64_t exp2 = 0x002AULL | (0x004ULL << 18) | (0x18D5ULL << 44);
        if (!send_cmd(dut, ddr, seq, CMD_READ_OSD, 0, 0, st, resp) || st != 0 || resp != exp2) {
            std::fprintf(stderr, "[FAIL] CMD_READ_OSD auto-clear mismatch: st=0x%X resp=0x%llX exp=0x%llX\n",
                         st, (unsigned long long)resp, (unsigned long long)exp2);
            return 1;
        }
        dut->joy_state = 0;
        std::printf("[PASS] CMD_READ_OSD verified (32-bit osd_status + Comp/Level + sticky triggers + gamepad)\n");

        // Test CMD_WRITE_OSD (masks momentary bits [0],[8],[12],[14],[21] & [31:30] via & 0x3FDF_AEFE)
        uint8_t prev_tgl = dut->osd_set_tgl;
        if (!send_cmd(dut, ddr, seq, CMD_WRITE_OSD, 0xD8F5D17BULL, 0, st, resp) ||
            st != 0 || resp != 0x18D5807AULL || dut->osd_set_val != 0x18D5807AU || dut->osd_set_tgl == prev_tgl) {
            std::fprintf(stderr, "[FAIL] CMD_WRITE_OSD mismatch: st=0x%X resp=0x%llX val=0x%X tgl=%u->%u\n",
                         st, (unsigned long long)resp, dut->osd_set_val, prev_tgl, dut->osd_set_tgl);
            return 1;
        }
        std::printf("[PASS] CMD_WRITE_OSD verified (val=0x18D5807A, momentary & top bits masked, toggle asserted)\n");
    }

    // 7. Test CMD_FLAC_ENCODE end-to-end DMA (2 slots x 2 frames = 37,632 B big-endian CD audio -> dr_flac!)
    {
        auto make_hdr = [](uint64_t total_samples) {
            std::vector<uint8_t> h(42, 0);
            h[0]='f'; h[1]='L'; h[2]='a'; h[3]='C';
            h[4]=0x80; h[7]=0x22;
            h[8]=0x09; h[9]=0x30; h[10]=0x09; h[11]=0x30;
            uint64_t packed = (44100ULL << 44) | (1ULL << 41) | (15ULL << 36) | (total_samples & 0xFFFFFFFFFULL);
            for (int i = 0; i < 8; i++) h[18 + i] = (uint8_t)((packed >> (56 - i * 8)) & 0xFFU);
            return h;
        };

        const int NF = 2; // 8-sector hunk = 2 x 2352 stereo samples = 18,816 B
        const int NSAMP = NF * 2352;
        std::vector<int16_t> pcm[2];
        uint32_t rng = 0x55AA1234U;
        for (int s = 0; s < 2; s++) {
            pcm[s].resize(NSAMP * 2);
            std::vector<uint8_t> be_bytes(NSAMP * 4);
            for (int i = 0; i < NSAMP; i++) {
                int16_t l, r;
                if (s == 0) {
                    double t = (double)i / 44100.0;
                    l = (int16_t)(14000.0 * std::sin(2.0 * M_PI * 440.0 * t) + 5000.0 * std::sin(2.0 * M_PI * 660.0 * t));
                    r = (int16_t)(12000.0 * std::sin(2.0 * M_PI * 440.0 * t) - 3000.0 * std::sin(2.0 * M_PI * 220.0 * t));
                } else {
                    rng = rng * 1664525U + 1013904223U;
                    l = (int16_t)((i < 2352) ? 0 : (int16_t)(rng >> 16));
                    rng = rng * 1664525U + 1013904223U;
                    r = (int16_t)((i < 2352) ? 0 : (int16_t)(rng >> 16));
                }
                pcm[s][i * 2 + 0] = l;
                pcm[s][i * 2 + 1] = r;
                be_bytes[i * 4 + 0] = (uint8_t)(((uint16_t)l) >> 8);
                be_bytes[i * 4 + 1] = (uint8_t)(((uint16_t)l) & 0xFFU);
                be_bytes[i * 4 + 2] = (uint8_t)(((uint16_t)r) >> 8);
                be_bytes[i * 4 + 3] = (uint8_t)(((uint16_t)r) & 0xFFU);
            }
            ddr.write_bytes(WORD_IN_BASE + s * WORD_SLOT_STEP, be_bytes.data(), be_bytes.size());
        }

        if (!send_cmd(dut, ddr, seq, CMD_FLAC_ENCODE, NF, 0x03, st, resp, &cyc) || st != 0) {
            std::fprintf(stderr, "[FAIL] CMD_FLAC_ENCODE failed: st=0x%X\n", st);
            return 1;
        }

        size_t tot_in = 0, tot_out = 0;
        for (int s = 0; s < 2; s++) {
            uint16_t olen = (uint16_t)((resp >> (s * 16)) & 0xFFFFU);
            tot_in  += NSAMP * 4;
            tot_out += olen;
            std::vector<uint8_t> flac_raw(olen);
            ddr.read_bytes(WORD_OUT_BASE + s * WORD_SLOT_STEP, flac_raw.data(), olen);

            std::vector<uint8_t> stream = make_hdr(NSAMP);
            stream.insert(stream.end(), flac_raw.begin(), flac_raw.end());
            drflac *dec = drflac_open_memory(stream.data(), stream.size(), NULL);
            if (!dec) {
                std::fprintf(stderr, "[FAIL] CMD_FLAC_ENCODE slot %d dr_flac open failed (olen=%u)\n", s, olen);
                return 1;
            }
            std::vector<int16_t> out_pcm(NSAMP * 2);
            drflac_uint64 got = drflac_read_pcm_frames_s16(dec, NSAMP, out_pcm.data());
            drflac_close(dec);
            if (got != (drflac_uint64)NSAMP || out_pcm != pcm[s]) {
                std::fprintf(stderr, "[FAIL] CMD_FLAC_ENCODE slot %d sample mismatch (olen=%u got=%llu) first16=",
                             s, olen, (unsigned long long)got);
                for (int b = 0; b < 16 && b < (int)olen; b++) std::fprintf(stderr, "%02X ", flac_raw[b]);
                std::fprintf(stderr, "\n");
                return 1;
            }
            std::printf("  FLAC Slot %d: %5d B -> %5u B (%5.1f%%) [dr_flac VERIFIED]\n",
                        s, NSAMP * 4, olen, 100.0 * olen / (double)(NSAMP * 4));
        }
        double mbps = ((double)tot_in / (double)cyc) * 100.0;
        std::printf("[PASS] CMD_FLAC_ENCODE end-to-end DMA: %zu B -> %zu B in %llu cyc (%.1f MB/s @ 100 MHz!)\n",
                    tot_in, tot_out, (unsigned long long)cyc, mbps);
    }

    // -------------------------------------------------------------------------
    // 7. Fused CMD_ZSTD_SHA_BATCH (v1.6): 4 x 8-frame (18,816 B) hunks with
    //    mixed ECC masks + partial zstd_lane_mask (slot 2 = self-dedup SHA-only!)
    //    Verify bit-exact SHA-1 (including 96B zero subcodes), all 4 CRC-16s
    //    in Word 10, AND libzstd decompression of ECC-scrubbed outputs!
    // -------------------------------------------------------------------------
    {
        if (!send_cmd(dut, ddr, seq, CMD_SHA1_INIT, 0, 0, st, resp, &cyc) || st != 0) {
            std::fprintf(stderr, "[FAIL] Fused SHA1_INIT failed\n");
            return 1;
        }

        const int FPH = 8;
        const size_t BASE_LEN = FPH * 2352;
        const size_t RAW_LEN  = FPH * 2448;
        const uint8_t ecc_masks[4] = { 0xFF, 0x55, 0xAA, 0x00 };
        const uint8_t zmask = 0x0B; // slots 0, 1, 3 compressed; slot 2 SHA+CRC only (self-dedup)

        std::vector<uint8_t> raw_base[4], scrubbed[4], raw_full[4];
        sha1_ctx_t sw_sha;
        sha1_init(&sw_sha);
        uint16_t exp_crc[4] = {0};

        uint32_t rng = 0x13579BDFU;
        for (int k = 0; k < 4; k++) {
            raw_base[k].resize(BASE_LEN);
            scrubbed[k].resize(BASE_LEN);
            raw_full[k].resize(RAW_LEN, 0);
            for (int f = 0; f < FPH; f++) {
                for (int b = 0; b < 2352; b++) {
                    rng = rng * 1664525U + 1013904223U;
                    // Mix compressible runs and pseudo-random data
                    uint8_t v = ((b & 0x3F) < 20) ? (uint8_t)((f + k + (b & 3)) & 0xFF)
                                                  : (uint8_t)(rng >> 24);
                    raw_base[k][f * 2352 + b] = v;
                    raw_full[k][f * 2448 + b] = v;
                    bool zero_ecc = ((ecc_masks[k] >> f) & 1) && (b < 12 || b >= 2076);
                    scrubbed[k][f * 2352 + b] = zero_ecc ? 0x00 : v;
                }
            }
            exp_crc[k] = ref_crc16(raw_full[k].data(), RAW_LEN);
            sha1_update(&sw_sha, raw_full[k].data(), RAW_LEN);
            ddr.write_bytes(WORD_IN_BASE + k * WORD_SLOT_STEP, raw_base[k].data(), BASE_LEN);
        }
        uint8_t exp_digest[20];
        sha1_final(&sw_sha, exp_digest);

        uint64_t arg0 = (uint64_t)BASE_LEN | (4ULL << 16) | ((uint64_t)zmask << 20) | ((uint64_t)FPH << 24) | (1ULL << 28); // high_comp=1!
        uint64_t arg1 = (uint64_t)ecc_masks[0] | ((uint64_t)ecc_masks[1] << 8) |
                        ((uint64_t)ecc_masks[2] << 16) | ((uint64_t)ecc_masks[3] << 24);

        if (!send_cmd(dut, ddr, seq, CMD_ZSTD_SHA_BATCH, arg0, arg1, st, resp, &cyc) || st != 0) {
            std::fprintf(stderr, "[FAIL] CMD_ZSTD_SHA_BATCH failed: st=0x%X\n", st);
            return 1;
        }

        uint64_t resp1 = ddr.mem[10]; // Word 10 = {crc3, crc2, crc1, crc0}
        for (int k = 0; k < 4; k++) {
            uint16_t got_crc = (uint16_t)((resp1 >> (k * 16)) & 0xFFFFU);
            if (got_crc != exp_crc[k]) {
                std::fprintf(stderr, "[FAIL] Fused CRC-16 mismatch slot %d: got 0x%04X exp 0x%04X\n",
                             k, got_crc, exp_crc[k]);
                return 1;
            }
            uint16_t olen = (uint16_t)((resp >> (k * 16)) & 0xFFFFU);
            if ((zmask >> k) & 1) {
                std::vector<uint8_t> comp(olen), decomp(BASE_LEN);
                ddr.read_bytes(WORD_OUT_BASE + k * WORD_SLOT_STEP, comp.data(), olen);
                size_t dsz = ZSTD_decompress(decomp.data(), decomp.size(), comp.data(), comp.size());
                if (ZSTD_isError(dsz) || dsz != BASE_LEN || decomp != scrubbed[k]) {
                    std::fprintf(stderr, "[FAIL] Fused Zstd/ECC mismatch slot %d (olen=%u dsz=%zu)\n",
                                 k, olen, dsz);
                    return 1;
                }
            } else if (olen != 0) {
                std::fprintf(stderr, "[FAIL] Fused non-Zstd slot %d expected olen=0 got %u\n", k, olen);
                return 1;
            }
        }

        // Finalize SHA-1 and verify exact 160-bit digest (including 96B zero subcodes!)
        uint64_t cyc_fin = 0;
        if (!send_cmd(dut, ddr, seq, CMD_SHA1_FINAL, 0, 0, st, resp, &cyc_fin) || st != 0) {
            std::fprintf(stderr, "[FAIL] Fused SHA1_FINAL failed\n");
            return 1;
        }
        uint64_t d0 = ddr.mem[6], d1 = ddr.mem[7], d2 = ddr.mem[8];
        uint32_t hw_h[5] = {
            (uint32_t)(d0 >> 32), (uint32_t)(d0 & 0xFFFFFFFFU),
            (uint32_t)(d1 >> 32), (uint32_t)(d1 & 0xFFFFFFFFU),
            (uint32_t)(d2 >> 32)
        };
        uint8_t hw_digest[20];
        for (int i = 0; i < 5; i++) {
            hw_digest[i * 4 + 0] = (uint8_t)(hw_h[i] >> 24);
            hw_digest[i * 4 + 1] = (uint8_t)(hw_h[i] >> 16);
            hw_digest[i * 4 + 2] = (uint8_t)(hw_h[i] >> 8);
            hw_digest[i * 4 + 3] = (uint8_t)(hw_h[i]);
        }
        if (std::memcmp(hw_digest, exp_digest, 20) != 0) {
            std::fprintf(stderr, "[FAIL] Fused SHA-1 digest mismatch!\n");
            return 1;
        }
        double mbps = ((double)(4 * RAW_LEN) / (double)cyc) * 100.0;
        std::printf("[PASS] CMD_ZSTD_SHA_BATCH (v1.6 fused): 4 hunks SHA1+CRC16+ECC+Zstd in %llu cyc (%.1f MB/s @ 100 MHz!)\n",
                    (unsigned long long)cyc, mbps);
    }

    delete dut;
    std::printf("ALL PHASE 3 4-LANE DDR3 DMA VERILATOR TESTS PASSED!\n");
    return 0;
}
