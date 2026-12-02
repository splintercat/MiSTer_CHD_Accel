// =============================================================================
// tb_zstd_lane.cpp — Verilator Bit-Exact Testbench for zstd_lane.sv
// Verifies every output frame directly against real libzstd ZSTD_decompress()
// and benchmarks ratio + throughput vs libzstd levels 1 & 3.
// =============================================================================
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "Vzstd_lane.h"
#include "verilated.h"
#include "zstd.h"

static void tick(Vzstd_lane *dut) {
    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

static bool run_case(Vzstd_lane *dut, const char *name,
                     const std::vector<uint8_t> &input,
                     bool high_comp = false,
                     bool verbose = true) {
    const size_t in_len = input.size();

    // 1. Load input bytes into lane BRAM
    dut->start     = 0;
    dut->high_comp = high_comp ? 1 : 0;
    dut->in_len    = (uint16_t)in_len;
    dut->in_wr_en  = 0;
    for (size_t i = 0; i < in_len; i++) {
        dut->in_wr_en   = 1;
        dut->in_wr_addr = (uint16_t)i;
        dut->in_wr_data = input[i];
        tick(dut);
    }
    dut->in_wr_en = 0;

    // 2. Pulse start
    dut->start = 1;
    tick(dut);
    dut->start = 0;

    // 3. Run until done
    uint64_t cycles = 0;
    const uint64_t max_cycles = 2000000ULL;
    while (!dut->done && cycles < max_cycles) {
        tick(dut);
        cycles++;
    }
    if (!dut->done) {
        std::fprintf(stderr, "[FAIL] %s: timed out after %llu cycles (len=%zu)\n",
                     name, (unsigned long long)cycles, in_len);
        return false;
    }

    const size_t out_len = dut->out_len;
    if (out_len < 9 || out_len > in_len + 16) {
        std::fprintf(stderr, "[FAIL] %s: unexpected out_len=%zu for in_len=%zu\n",
                     name, out_len, in_len);
        return false;
    }

    // 4. Read compressed Zstd frame out of out_mem (1-cycle synchronous read)
    std::vector<uint8_t> zframe(out_len);
    for (size_t i = 0; i < out_len; i++) {
        dut->out_rd_addr = (uint16_t)i;
        tick(dut);
        zframe[i] = dut->out_rd_data;
    }

    // 5. Verify RFC 8878 frame header content size via libzstd
    unsigned long long fcs = ZSTD_getFrameContentSize(zframe.data(), zframe.size());
    if (fcs != (unsigned long long)in_len) {
        std::fprintf(stderr, "[FAIL] %s: ZSTD_getFrameContentSize returned %llu (expected %zu)\n",
                     name, fcs, in_len);
        return false;
    }

    // 6. Decompress with real libzstd and verify bit-for-bit equality!
    std::vector<uint8_t> decoded(in_len + 16, 0xA5);
    size_t dret = ZSTD_decompress(decoded.data(), in_len, zframe.data(), zframe.size());
    if (ZSTD_isError(dret)) {
        std::fprintf(stderr, "[FAIL] %s: ZSTD_decompress ERROR: %s (in=%zu, out=%zu)\n",
                     name, ZSTD_getErrorName(dret), in_len, out_len);
        std::fprintf(stderr, "  First 48 bytes of HW frame: ");
        for (size_t i = 0; i < std::min<size_t>(48, out_len); i++) {
            std::fprintf(stderr, "%02X ", zframe[i]);
        }
        std::fprintf(stderr, "\n");
        // Parse block & literals header for instant diagnosis
        size_t pos = (in_len < 256) ? 6 : 7;
        uint32_t bh = zframe[pos] | (zframe[pos+1] << 8) | (zframe[pos+2] << 16);
        uint32_t btype = (bh >> 1) & 3, bsize = bh >> 3;
        pos += 3;
        uint8_t l0 = zframe[pos];
        uint32_t ltype = l0 & 3, lfmt = (l0 >> 2) & 3;
        std::fprintf(stderr, "  blk: type=%u size=%u (actual=%zu) | lit: type=%u fmt=%u\n",
                     btype, bsize, out_len - pos, ltype, lfmt);
        if (ltype == 2) {
            uint32_t regen = 0, comp = 0, lhdr = 0;
            if (lfmt <= 1) {
                uint32_t v = zframe[pos] | (zframe[pos+1] << 8) | (zframe[pos+2] << 16);
                regen = (v >> 4) & 0x3FF; comp = (v >> 14) & 0x3FF; lhdr = 3;
            } else if (lfmt == 2) {
                uint32_t v = zframe[pos] | (zframe[pos+1] << 8) | (zframe[pos+2] << 16) | (zframe[pos+3] << 24);
                regen = (v >> 4) & 0x3FFF; comp = (v >> 18) & 0x3FFF; lhdr = 4;
            } else {
                uint64_t v = zframe[pos] | ((uint64_t)zframe[pos+1]<<8) | ((uint64_t)zframe[pos+2]<<16) |
                             ((uint64_t)zframe[pos+3]<<24) | ((uint64_t)zframe[pos+4]<<32);
                regen = (uint32_t)((v >> 4) & 0x3FFFF); comp = (uint32_t)((v >> 22) & 0x3FFFF); lhdr = 5;
            }
            uint8_t th = zframe[pos + lhdr];
            std::fprintf(stderr, "  huf: regen=%u comp=%u lhdr=%u tree_hdr_b0=%u\n", regen, comp, lhdr, th);
            size_t spos = pos + lhdr + comp;
            if (spos + 2 < out_len) {
                std::fprintf(stderr, "  seq_hdr @%zu (rem=%zu): ", spos, out_len - spos);
                for (size_t k = 0; k < std::min<size_t>(24, out_len - spos); k++)
                    std::fprintf(stderr, "%02X ", zframe[spos + k]);
                std::fprintf(stderr, "\n");
            }
        }
        return false;
    }
    if (dret != in_len) {
        std::fprintf(stderr, "[FAIL] %s: decoded size %zu != expected %zu\n", name, dret, in_len);
        return false;
    }
    if (in_len > 0 && std::memcmp(decoded.data(), input.data(), in_len) != 0) {
        for (size_t i = 0; i < in_len; i++) {
            if (decoded[i] != input[i]) {
                std::fprintf(stderr, "[FAIL] %s: byte mismatch at offset %zu (got 0x%02X, exp 0x%02X)\n",
                             name, i, decoded[i], input[i]);
                break;
            }
        }
        return false;
    }

    if (verbose) {
        std::vector<uint8_t> sw1(ZSTD_compressBound(in_len));
        std::vector<uint8_t> sw3(ZSTD_compressBound(in_len));
        std::vector<uint8_t> sw6(ZSTD_compressBound(in_len));
        size_t sw1_len = ZSTD_compress(sw1.data(), sw1.size(), input.data(), in_len, 1);
        size_t sw3_len = ZSTD_compress(sw3.data(), sw3.size(), input.data(), in_len, 3);
        size_t sw6_len = ZSTD_compress(sw6.data(), sw6.size(), input.data(), in_len, 6);
        double mbps = (cycles > 0) ? (((double)in_len / (double)cycles) * 100.0) : 0.0;
        double hw_pct  = (in_len > 0) ? (100.0 * (double)out_len / (double)in_len) : 0.0;
        double sw1_pct = (in_len > 0) ? (100.0 * (double)sw1_len / (double)in_len) : 0.0;
        double sw3_pct = (in_len > 0) ? (100.0 * (double)sw3_len / (double)in_len) : 0.0;
        double sw6_pct = (in_len > 0) ? (100.0 * (double)sw6_len / (double)in_len) : 0.0;
        std::printf("[PASS] %-28s [%s] | in=%5zu -> hw=%5zu (%5.1f%%) | sw1=%5zu (%5.1f%%) | sw3=%5zu (%5.1f%%) | sw6=%5zu (%5.1f%%) | %6llu cyc (%5.1f MB/s)\n",
                    name, high_comp ? "HI" : "LO", in_len, out_len, hw_pct, sw1_len, sw1_pct, sw3_len, sw3_pct, sw6_len, sw6_pct,
                    (unsigned long long)cycles, mbps);
    }
    return true;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);

    Vzstd_lane *dut = new Vzstd_lane;
    dut->rst_n       = 0;
    dut->in_wr_en    = 0;
    dut->in_wr_addr  = 0;
    dut->in_wr_data  = 0;
    dut->start       = 0;
    dut->high_comp   = 0;
    dut->in_len      = 0;
    dut->out_rd_addr = 0;
    for (int i = 0; i < 4; i++) tick(dut);
    dut->rst_n = 1;
    tick(dut);

    // 1. Edge cases: empty & tiny sizes & FCS 255/256 boundary
    if (!run_case(dut, "empty_0B", {})) return 1;
    if (!run_case(dut, "single_1B", {0x42})) return 1;
    if (!run_case(dut, "rle_15B", std::vector<uint8_t>(15, 0x00))) return 1;
    if (!run_case(dut, "raw_15B", {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15})) return 1;

    std::vector<uint8_t> b255(255), b256(256), b257(257);
    for (size_t i = 0; i < 257; i++) {
        uint8_t v = (uint8_t)((i % 13) + 'A');
        if (i < 255) b255[i] = v;
        if (i < 256) b256[i] = v;
        b257[i] = v;
    }
    if (!run_case(dut, "boundary_255B_1B_FCS", b255)) return 1;
    if (!run_case(dut, "boundary_256B_2B_FCS", b256)) return 1;
    if (!run_case(dut, "boundary_257B_2B_FCS", b257)) return 1;

    // 2. All-zero CHD hunks (RLE fast-path)
    if (!run_case(dut, "chd_4f_zeros_9408B",  std::vector<uint8_t>(9408, 0x00))) return 1;
    if (!run_case(dut, "chd_8f_zeros_18816B", std::vector<uint8_t>(18816, 0x00))) return 1;

    // 3. Incompressible pure random (Raw block fallback + MAX_IN_BYTES=20480)
    auto make_rand = [](size_t n, uint32_t seed) {
        std::vector<uint8_t> v(n);
        uint32_t x = seed;
        for (size_t i = 0; i < n; i++) {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            v[i] = (uint8_t)(x & 0xFF);
        }
        return v;
    };
    if (!run_case(dut, "rand_9408B_raw_fallback",  make_rand(9408,  0x13579BDF))) return 1;
    if (!run_case(dut, "rand_18816B_raw_fallback", make_rand(18816, 0x2468ACE1))) return 1;
    if (!run_case(dut, "rand_20480B_max_size",     make_rand(20480, 0x99887766))) return 1;

    // 4. Structured PS1/ISO9660-like 8-frame CHD hunk (18,816 B):
    //    8 scrubbed 2352-byte Mode1 sectors with headers, directory records, tables, code
    {
        std::vector<uint8_t> iso(18816, 0);
        const char *phrase = "PLAYSTATION_CD001_LUNAR_SILVER_STAR_STORY_COMPLETE_SLUS_00628_DATA_BLOCK_";
        size_t plen = std::strlen(phrase);
        uint32_t rng = 0x55AA1234;
        for (int sec = 0; sec < 8; sec++) {
            uint8_t *s = iso.data() + sec * 2352;
            // Bytes 0..11 scrubbed zero, 12..15 MSF header
            s[12] = 0x00; s[13] = 0x02; s[14] = (uint8_t)sec; s[15] = 0x01;
            // Bytes 16..2063: mix of repeated structures, zero runs, and semi-random game data
            for (int i = 16; i < 1024; i++) {
                s[i] = (uint8_t)phrase[(i + sec * 7) % plen];
            }
            for (int i = 1024; i < 1600; i += 16) {
                // 16-byte structs with repeating patterns (exercises rep1/rep2/rep3 + ll==0!)
                s[i + 0] = 0x10; s[i + 1] = 0x00; s[i + 2] = (uint8_t)(i >> 4); s[i + 3] = (uint8_t)sec;
                for (int k = 4; k < 16; k++) s[i + k] = (uint8_t)((k * 17 + (i & 0x30)) & 0xFF);
            }
            for (int i = 1600; i < 2064; i++) {
                rng = rng * 1664525U + 1013904223U;
                s[i] = (uint8_t)(rng >> 26); // 6-bit entropy like textures/LZ game assets
            }
            // Bytes 2064..2351 scrubbed zero (ECC cleared)
        }
        if (!run_case(dut, "psx_mode1_scrubbed_18816B", iso, false)) return 1;
        if (!run_case(dut, "psx_mode1_scrubbed_18816B", iso, true))  return 1;
    }

    // 5. Realistic mixed binary + repeated blocks (similar to ~62% ratio PSX game hunk)
    {
        std::vector<uint8_t> game(18816);
        uint32_t rng = 0xDEADBEEF;
        // Build a 1024-byte "asset dictionary" and draw chunks + random noise
        std::vector<uint8_t> dict = make_rand(1024, 0xCAFEBABE);
        size_t pos = 0;
        while (pos < game.size()) {
            rng = rng * 1664525U + 1013904223U;
            if ((rng >> 24) < 110) {
                // Copy 8..40 bytes from dict (repeated game tiles/opcodes)
                size_t doff = (rng >> 8) & 511;
                size_t dlen = 8 + ((rng >> 17) & 31);
                for (size_t k = 0; k < dlen && pos < game.size(); k++) {
                    game[pos++] = dict[(doff + k) % dict.size()];
                }
            } else {
                // Random literals (uncompressible texture/FMV bytes)
                size_t rlen = 4 + ((rng >> 16) & 15);
                for (size_t k = 0; k < rlen && pos < game.size(); k++) {
                    rng = rng * 1664525U + 1013904223U;
                    game[pos++] = (uint8_t)(rng >> 24);
                }
            }
        }
        if (!run_case(dut, "psx_mixed_assets_18816B", game, false)) return 1;
        if (!run_case(dut, "psx_mixed_assets_18816B", game, true))  return 1;
    }

    // 5b. Skewed binary (exercises FSE-64 weights >128 symbols + Huffman-only & 4-stream!)
    {
        std::vector<uint8_t> skewed(18816);
        uint32_t rng = 0x77112233;
        for (size_t i = 0; i < skewed.size(); i++) {
            rng = rng * 1664525U + 1013904223U;
            uint32_t r = (rng >> 24);
            if (r < 90)       skewed[i] = 0x00;
            else if (r < 140) skewed[i] = (uint8_t)((rng >> 16) & 0x0F);
            else if (r < 210) skewed[i] = (uint8_t)(0x40 + ((rng >> 16) & 0x1F));
            else              skewed[i] = (uint8_t)((rng >> 16) & 0xFF); // all 256 symbols!
        }
        if (!run_case(dut, "psx_skewed_256sym_18816B", skewed, false)) return 1;
        if (!run_case(dut, "psx_skewed_256sym_18816B", skewed, true))  return 1;
    }

    // 5c. Small ASCII (<128 symbols, exercises Direct 4-bit weights & 1-stream Huffman)
    {
        std::vector<uint8_t> ascii(220);
        uint32_t rng = 0x12344321;
        const char *alpha = "eeeeeettttaaaaoooiiinnnssshhrrddllccuummwwffggyyppbb";
        size_t alen = std::strlen(alpha);
        for (size_t i = 0; i < ascii.size(); i++) {
            rng = rng * 1664525U + 1013904223U;
            ascii[i] = (uint8_t)alpha[(rng >> 16) % alen];
        }
        if (!run_case(dut, "ascii_1stream_220B", ascii, true)) return 1;
    }

    // 6. Stress test: >128 sequences, ll==0 consecutive rep matches, and >4095 match cap
    {
        std::vector<uint8_t> stress(18816);
        // Alternating 4-byte pattern with 1-byte tweak -> thousands of short sequences!
        for (size_t i = 0; i < stress.size(); i++) {
            size_t blk = i / 5;
            size_t rem = i % 5;
            if (rem < 4) stress[i] = (uint8_t)(0x30 + rem + ((blk & 3) * 16));
            else         stress[i] = (uint8_t)(blk & 0xFF);
        }
        if (!run_case(dut, "stress_high_nbseq_18816B", stress, false)) return 1;
        if (!run_case(dut, "stress_high_nbseq_18816B", stress, true))  return 1;
    }

    // 7. Generation-tag wraparound test: 35 back-to-back hunks (exercises gen_tag 1..31 -> clear)
    for (int iter = 0; iter < 35; iter++) {
        std::vector<uint8_t> v(2048);
        uint32_t rng = 0x10000001U + (uint32_t)iter * 0x9E3779B9U;
        for (size_t i = 0; i < v.size(); i++) {
            if ((i & 31) < 12) {
                v[i] = (uint8_t)((i & 15) ^ (iter & 7));
            } else {
                rng = rng * 1664525U + 1013904223U;
                v[i] = (uint8_t)(rng >> 26);
            }
        }
        if (!run_case(dut, "gentag_wrap", v, (iter & 1) != 0, false)) return 1;
    }
    std::printf("[PASS] gentag_wrap_35_hunks         | 35 back-to-back hunks verified (gen_tag 1..31 wrap + clear)\n");

    delete dut;
    std::printf("ALL ZSTD_LANE VERILATOR + LIBZSTD BIT-EXACT TESTS PASSED!\n");
    return 0;
}
