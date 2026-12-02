// =============================================================================
// tb_sdram_chains.cpp — Cycle-Accurate Verilator Testbench for 16-bit SDR SDRAM
// Controller + 4-Lane Arbiter + 64K x 16-Deep Linked-Chain Zstd Engine
// =============================================================================
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Vsdram_chains_tb_top.h"
#include "verilated.h"
#include "zstd.h"

// Cycle-accurate 16-bit SDR SDRAM chip model (CAS=3, Burst-2, Auto-Precharge,
// 4 banks x 512 rows x 512 16-bit columns = 2 MiB, sampled on rising SDRAM_CLK!)
struct SdramChipModel {
    bool present = true;
    std::vector<uint16_t> mem; // [bank][row][col] = 4 * 512 * 512 = 1M halfwords
    int active_row[4] = {-1, -1, -1, -1};

    // Write burst-2 state
    bool wr_burst_word1 = false;
    int  wr_bank = 0, wr_row = 0, wr_col = 0;

    // CAS=3 Read pipeline (up to 4-stage shift register driven on rising SDRAM_CLK;
    // extra_io_delay=1 models real Cyclone V tCO_clk + tAC + t_in_iob ~ 10.75 ns!)
    int      extra_io_delay  = 0;
    bool     rd_oe_pipe[4]   = {false, false, false, false};
    uint16_t rd_data_pipe[4] = {0, 0, 0, 0};
    bool     rd_burst_word1  = false;
    int      rd_bank = 0, rd_row = 0, rd_col = 0;

    // Current outputs driven onto DQ bus after rising SDRAM_CLK (tAC)
    bool     cur_oe   = false;
    uint16_t cur_data = 0xFFFF;

    SdramChipModel() : mem(4 * 512 * 512, 0) {}

    void reset(bool is_present, int io_delay = 0) {
        present = is_present;
        extra_io_delay = io_delay;
        std::fill(mem.begin(), mem.end(), 0);
        for (int b = 0; b < 4; b++) active_row[b] = -1;
        wr_burst_word1 = false;
        rd_burst_word1 = false;
        for (int i = 0; i < 4; i++) { rd_oe_pipe[i] = false; rd_data_pipe[i] = 0; }
        cur_oe = false;
        cur_data = 0xFFFF;
    }

    inline size_t idx(int bank, int row, int col) const {
        return (size_t)(((bank & 3) << 18) | ((row & 511) << 9) | (col & 511));
    }

    // Called on rising edge of SDRAM_CLK (= falling edge of clk!)
    void on_sdram_clk_posedge(Vsdram_chains_tb_top *dut) {
        if (!present) {
            cur_oe   = true;
            cur_data = 0xFFFF; // Floating/unpopulated bus pull-up
            return;
        }

        // Advance CAS=3 read pipeline (extra_io_delay=1 shifts eye by +10 ns for real Cyclone V silicon)
        int tap = (extra_io_delay > 0) ? 3 : 2;
        cur_oe   = rd_oe_pipe[tap];
        cur_data = rd_data_pipe[tap];
        rd_oe_pipe[3]   = rd_oe_pipe[2];
        rd_data_pipe[3] = rd_data_pipe[2];
        rd_oe_pipe[2]   = rd_oe_pipe[1];
        rd_data_pipe[2] = rd_data_pipe[1];
        rd_oe_pipe[1]   = rd_oe_pipe[0];
        rd_data_pipe[1] = rd_data_pipe[0];
        rd_oe_pipe[0]   = false;
        rd_data_pipe[0] = 0;

        // If a burst-2 read word 1 is queued, push it into stage 0 now
        if (rd_burst_word1) {
            rd_oe_pipe[0]   = true;
            rd_data_pipe[0] = mem[idx(rd_bank, rd_row, rd_col + 1)];
            rd_burst_word1  = false;
            active_row[rd_bank] = -1; // Auto-precharge
        }

        // If a burst-2 write word 1 is queued, capture it now
        if (wr_burst_word1) {
            if (!dut->SDRAM_DQML && !dut->SDRAM_DQMH) {
                mem[idx(wr_bank, wr_row, wr_col + 1)] = dut->sd_dq_from_ctrl;
            }
            wr_burst_word1 = false;
            active_row[wr_bank] = -1; // Auto-precharge
        }

        // Decode SDRAM command on {nCS, nRAS, nCAS, nWE}
        int cmd = ((dut->SDRAM_nCS & 1) << 3) |
                  ((dut->SDRAM_nRAS & 1) << 2) |
                  ((dut->SDRAM_nCAS & 1) << 1) |
                  (dut->SDRAM_nWE & 1);
        int ba = dut->SDRAM_BA & 3;
        int a  = dut->SDRAM_A & 0x1FFF;

        switch (cmd) {
            case 0x3: // ACTIVATE
                active_row[ba] = a & 511;
                break;
            case 0x5: // READ (Burst-2, CAS=3)
                if (active_row[ba] >= 0) {
                    int col = a & 511;
                    rd_oe_pipe[0]   = true;
                    rd_data_pipe[0] = mem[idx(ba, active_row[ba], col)];
                    rd_burst_word1  = true;
                    rd_bank         = ba;
                    rd_row          = active_row[ba];
                    rd_col          = col;
                }
                break;
            case 0x4: // WRITE (Burst-2)
                if (active_row[ba] >= 0) {
                    int col = a & 511;
                    if (!dut->SDRAM_DQML && !dut->SDRAM_DQMH) {
                        mem[idx(ba, active_row[ba], col)] = dut->sd_dq_from_ctrl;
                    }
                    wr_burst_word1 = true;
                    wr_bank        = ba;
                    wr_row         = active_row[ba];
                    wr_col         = col;
                }
                break;
            case 0x2: // PRECHARGE
                if (a & 0x400) {
                    for (int b = 0; b < 4; b++) active_row[b] = -1;
                } else {
                    active_row[ba] = -1;
                }
                break;
            default: // NOP / REF / LMR
                break;
        }
    }
};

static void tick(Vsdram_chains_tb_top *dut, SdramChipModel &sdram) {
    // 1. Falling edge of clk = RISING edge of SDRAM_CLK (~clk)!
    //    First, negedge clk in sdram_ctrl captures PREVIOUS DQ driven by chip (tAC from prev edge).
    //    Then chip samples commands on rising SDRAM_CLK and updates DQ after tAC!
    dut->sd_dq_chip_oe   = sdram.cur_oe ? 1 : 0;
    dut->sd_dq_from_chip = sdram.cur_data;
    dut->clk = 0;
    dut->eval();

    // Now chip processes the SDRAM_CLK rising edge (updates DQ for NEXT negedge clk!)
    sdram.on_sdram_clk_posedge(dut);
    dut->sd_dq_chip_oe   = sdram.cur_oe ? 1 : 0;
    dut->sd_dq_from_chip = sdram.cur_data;
    dut->eval();

    // 2. Rising edge of clk (sdram_ctrl FSM advances, drives next cmd/write word)
    dut->clk = 1;
    dut->eval();
}

static bool run_case(Vsdram_chains_tb_top *dut, SdramChipModel &sdram,
                     const char *name, const std::vector<uint8_t> &input,
                     bool high_comp) {
    const size_t in_len = input.size();
    dut->start     = 0;
    dut->high_comp = high_comp ? 1 : 0;
    dut->in_len    = (uint16_t)in_len;
    dut->in_wr_en  = 0;
    for (size_t i = 0; i < in_len; i++) {
        dut->in_wr_en   = 1;
        dut->in_wr_addr = (uint16_t)i;
        dut->in_wr_data = input[i];
        tick(dut, sdram);
    }
    dut->in_wr_en = 0;

    dut->start = 1;
    tick(dut, sdram);
    dut->start = 0;

    uint64_t cycles = 0;
    const uint64_t max_cycles = 15000000ULL;
    while (!dut->done && cycles < max_cycles) {
        tick(dut, sdram);
        cycles++;
    }
    if (!dut->done) {
        std::fprintf(stderr, "[FAIL] %s: timed out after %llu cycles\n",
                     name, (unsigned long long)cycles);
        return false;
    }

    const size_t out_len = dut->out_len;
    std::vector<uint8_t> zframe(out_len);
    for (size_t i = 0; i < out_len; i++) {
        dut->out_rd_addr = (uint16_t)i;
        tick(dut, sdram);
        zframe[i] = dut->out_rd_data;
    }

    std::vector<uint8_t> decoded(in_len + 16, 0xA5);
    size_t dret = ZSTD_decompress(decoded.data(), in_len, zframe.data(), zframe.size());
    if (ZSTD_isError(dret) || dret != in_len || std::memcmp(decoded.data(), input.data(), in_len) != 0) {
        std::fprintf(stderr, "[FAIL] %s: bit-exact verify failed (dret=%zu, err=%s)\n",
                     name, dret, ZSTD_isError(dret) ? ZSTD_getErrorName(dret) : "mismatch");
        return false;
    }

    std::vector<uint8_t> sw_buf(ZSTD_compressBound(in_len));
    size_t sw3 = ZSTD_compress(sw_buf.data(), sw_buf.size(), input.data(), in_len, 3);
    size_t sw6 = ZSTD_compress(sw_buf.data(), sw_buf.size(), input.data(), in_len, 6);
    size_t sw9 = ZSTD_compress(sw_buf.data(), sw_buf.size(), input.data(), in_len, 9);
    double mbps_4lane = (cycles > 0) ? (4.0 * (double)in_len * 100.0 / (double)cycles) : 0.0;
    std::printf("[PASS] %-28s [%s]: %5zu -> %5zu B (%5.1f%%) | sw3=%5zu sw6=%5zu sw9=%5zu | %7llu cyc (~%4.1f MB/s 4L)\n",
                name, high_comp ? "ULTRA" : "FAST ",
                in_len, out_len, 100.0 * (double)out_len / (double)in_len,
                sw3, sw6, sw9, (unsigned long long)cycles, mbps_4lane);
    return true;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    Vsdram_chains_tb_top *dut = new Vsdram_chains_tb_top;
    SdramChipModel sdram;

    // -------------------------------------------------------------------------
    // Test 1: Unpopulated SDRAM (bare DE10-Nano) -> BIST must cleanly fail!
    // -------------------------------------------------------------------------
    sdram.reset(false);
    dut->reset = 1;
    for (int i = 0; i < 6; i++) tick(dut, sdram);
    dut->reset = 0;
    int wait = 0;
    while (!dut->init_done && wait < 5000) { tick(dut, sdram); wait++; }
    if (!dut->init_done || dut->sdram_ok || dut->sdram_ready) {
        std::fprintf(stderr, "[FAIL] Bare-board SDRAM BIST test: init_done=%d sdram_ok=%d sdram_ready=%d\n",
                     dut->init_done, dut->sdram_ok, dut->sdram_ready);
        return 1;
    }
    std::printf("[PASS] Bare-board (no SDRAM) BIST detection: init_done=1 sdram_ok=0 sdram_ready=0 (%d cyc)\n", wait);

    // -------------------------------------------------------------------------
    // Test 2a: Real Cyclone V silicon I/O round-trip (+10 ns -> tap 5) BIST!
    // -------------------------------------------------------------------------
    sdram.reset(true, 1);
    dut->reset = 1;
    for (int i = 0; i < 6; i++) tick(dut, sdram);
    dut->reset = 0;
    wait = 0;
    while (!dut->sdram_ready && wait < 5000) { tick(dut, sdram); wait++; }
    if (!dut->init_done || !dut->sdram_ok || !dut->sdram_ready) {
        std::fprintf(stderr, "[FAIL] Silicon-delay (+10ns) SDRAM BIST: init_done=%d sdram_ok=%d sdram_ready=%d\n",
                     dut->init_done, dut->sdram_ok, dut->sdram_ready);
        return 1;
    }
    std::printf("[PASS] Real-silicon (+10ns I/O) SDRAM BIST & Ready: init_done=1 sdram_ok=1 sdram_ready=1 (%d cyc)\n", wait);

    // -------------------------------------------------------------------------
    // Test 2b: Ideal 0-ns SDR SDRAM (auto-calibrates tap 5->4) + 64K x 16-deep Zstd!
    // -------------------------------------------------------------------------
    sdram.reset(true, 0);
    dut->reset = 1;
    for (int i = 0; i < 6; i++) tick(dut, sdram);
    dut->reset = 0;
    wait = 0;
    while (!dut->sdram_ready && wait < 5000) { tick(dut, sdram); wait++; }
    if (!dut->init_done || !dut->sdram_ok || !dut->sdram_ready) {
        std::fprintf(stderr, "[FAIL] Populated SDRAM BIST test: init_done=%d sdram_ok=%d sdram_ready=%d\n",
                     dut->init_done, dut->sdram_ok, dut->sdram_ready);
        return 1;
    }
    std::printf("[PASS] Populated SDRAM BIST & Ready: init_done=1 sdram_ok=1 sdram_ready=1 (%d cyc)\n", wait);

    bool ok = true;

    // Realistic PSX Mode-1 scrubbed hunk (18816 B)
    {
        std::vector<uint8_t> v(18816, 0);
        uint32_t s = 0x13579BDFU;
        for (int f = 0; f < 8; f++) {
            size_t base = (size_t)f * 2352;
            v[base + 12] = 0x00; v[base + 13] = (uint8_t)(f + 2); v[base + 14] = 0x00; v[base + 15] = 0x01;
            for (int i = 0; i < 2048; i++) {
                if ((i & 31) < 16) v[base + 16 + i] = (uint8_t)((i * 7 + f * 3) & 0x3F);
                else if ((i & 63) < 48) { s = s * 1664525U + 1013904223U; v[base + 16 + i] = (uint8_t)((s >> 24) & 0x0F); }
                else v[base + 16 + i] = 0x00;
            }
        }
        ok &= run_case(dut, sdram, "psx_mode1_scrubbed_18816B", v, true);
    }

    // Realistic PSX mixed assets with long-distance repeated blocks (challenges 2-way vs 16-deep chains!)
    {
        std::vector<uint8_t> v(18816);
        uint32_t s = 0xDEADBEEFU;
        for (size_t i = 0; i < v.size(); i++) {
            if ((i % 256) < 64) {
                v[i] = (uint8_t)("PLAYSTATION_TEXTURE_HEADER_TILE_0123456789ABCDEF_PSX_CDROM_DATA_"[i % 64]);
            } else if ((i % 512) < 128) {
                v[i] = (uint8_t)((i >> 2) ^ (i & 0x1F));
            } else {
                s = s * 1664525U + 1013904223U;
                v[i] = (uint8_t)(s >> 24);
            }
        }
        ok &= run_case(dut, sdram, "psx_mixed_assets_18816B", v, true);
    }

    // Hash-collision stress vector: many distant occurrences sharing the same 4-byte prefix
    // ("ABCD" followed by different suffixes, with the BEST match buried 6 occurrences back!)
    {
        std::vector<uint8_t> v(18816, 0);
        uint32_t s = 0x42424242U;
        for (size_t i = 0; i < v.size(); i++) {
            s = s * 1664525U + 1013904223U;
            v[i] = (uint8_t)(s >> 24);
        }
        // Plant 10 chunks starting with "PSX!" spaced 1000 B apart; chunk 0 & chunk 9 share a 128B payload!
        for (int k = 0; k < 10; k++) {
            size_t off = (size_t)k * 1000;
            v[off + 0] = 'P'; v[off + 1] = 'S'; v[off + 2] = 'X'; v[off + 3] = '!';
            if (k == 0 || k == 9) {
                for (int j = 4; j < 132; j++) v[off + j] = (uint8_t)(0xA0 ^ (j * 13));
            } else {
                v[off + 4] = (uint8_t)k; // different suffix -> pollutes 2-way M10K bucket!
            }
        }
        ok &= run_case(dut, sdram, "sdram_deep_chain_18816B", v, true);
    }

    delete dut;
    if (!ok) {
        std::fprintf(stderr, "\n=== SDRAM CHAINS TESTBENCH FAILED ===\n");
        return 1;
    }
    std::printf("\n=== ALL SDRAM CHAINS VERILATOR TESTS PASSED 100%% BIT-EXACT ===\n");
    return 0;
}
