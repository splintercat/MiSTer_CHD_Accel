// =============================================================================
// tb_hash_crc.cpp — Verilator Bit-Exact Testbench for sha1_stream & crc16_ccitt
// =============================================================================
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Vsha1_stream.h"
#include "Vcrc16_ccitt.h"
#include "verilated.h"

#include "../sw/src/sha1.h"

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

static void sha1_tick(Vsha1_stream *dut) {
    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

static void crc_tick(Vcrc16_ccitt *dut) {
    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

static bool test_sha1_msg(Vsha1_stream *dut, const uint8_t *msg, size_t len,
                          bool finish_on_last_byte, bool random_pauses,
                          uint64_t *cycles_out) {
    uint8_t expected[20];
    sha1_oneshot(msg, len, expected);

    // Pulse start
    dut->start    = 1;
    dut->in_valid = 0;
    dut->in_data  = 0;
    dut->finish   = 0;
    sha1_tick(dut);
    dut->start    = 0;

    uint64_t cyc = 0;
    size_t pos = 0;
    bool sent_finish = false;

    if (len == 0) {
        dut->in_valid = 0;
        dut->finish   = 1;
        sha1_tick(dut);
        cyc++;
        dut->finish   = 0;
        sent_finish   = true;
    }

    while (!sent_finish) {
        if (random_pauses && ((cyc * 7 + pos * 13) % 11 == 0)) {
            dut->in_valid = 0;
            dut->finish   = 0;
            sha1_tick(dut);
            cyc++;
            continue;
        }

        if (pos < len) {
            dut->in_valid = 1;
            dut->in_data  = msg[pos];
            dut->finish   = (finish_on_last_byte && pos + 1 == len) ? 1 : 0;
            bool will_accept = (dut->in_ready != 0);
            sha1_tick(dut);
            cyc++;
            if (will_accept) {
                pos++;
                if (finish_on_last_byte && pos == len) {
                    sent_finish = true;
                }
            }
        } else {
            dut->in_valid = 0;
            dut->finish   = 1;
            bool will_accept = (dut->in_ready != 0);
            sha1_tick(dut);
            cyc++;
            if (will_accept) {
                sent_finish = true;
            }
        }
    }

    dut->in_valid = 0;
    dut->finish   = 0;

    int timeout = 500;
    while (!dut->done && timeout-- > 0) {
        sha1_tick(dut);
        cyc++;
    }
    if (!dut->done) {
        std::fprintf(stderr, "[FAIL] sha1_stream timed out (len=%zu)\n", len);
        return false;
    }

    // Verilator represents 160-bit WData as 5x 32-bit little-endian words: digest[4] is MSB (h0)
    uint8_t got[20];
    for (int w = 0; w < 5; w++) {
        uint32_t word = dut->digest[4 - w];
        got[w * 4 + 0] = (uint8_t)(word >> 24);
        got[w * 4 + 1] = (uint8_t)(word >> 16);
        got[w * 4 + 2] = (uint8_t)(word >> 8);
        got[w * 4 + 3] = (uint8_t)(word);
    }

    if (std::memcmp(got, expected, 20) != 0) {
        std::fprintf(stderr, "[FAIL] SHA-1 mismatch (len=%zu, finish_on_last=%d, pauses=%d)\n",
                     len, (int)finish_on_last_byte, (int)random_pauses);
        std::fprintf(stderr, "  expected: ");
        for (int i = 0; i < 20; i++) std::fprintf(stderr, "%02x", expected[i]);
        std::fprintf(stderr, "\n  got     : ");
        for (int i = 0; i < 20; i++) std::fprintf(stderr, "%02x", got[i]);
        std::fprintf(stderr, "\n");
        return false;
    }

    if (cycles_out) *cycles_out = cyc;
    return true;
}

static bool test_crc16_msg(Vcrc16_ccitt *dut, const uint8_t *msg, size_t len) {
    uint16_t exp = ref_crc16(msg, len);
    dut->init     = 1;
    dut->in_valid = 0;
    dut->in_data  = 0;
    crc_tick(dut);
    dut->init     = 0;

    for (size_t i = 0; i < len; i++) {
        dut->in_valid = 1;
        dut->in_data  = msg[i];
        crc_tick(dut);
    }
    dut->in_valid = 0;
    dut->eval();

    if (dut->crc != exp) {
        std::fprintf(stderr, "[FAIL] CRC16 mismatch (len=%zu): expected 0x%04X, got 0x%04X\n",
                     len, exp, (unsigned)dut->crc);
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);

    Vsha1_stream *sha = new Vsha1_stream;
    Vcrc16_ccitt *crc = new Vcrc16_ccitt;

    // Reset both modules
    sha->rst_n = 0; sha->start = 0; sha->in_valid = 0; sha->finish = 0; sha->in_data = 0;
    crc->rst_n = 0; crc->init  = 0; crc->in_valid = 0; crc->in_data = 0;
    for (int i = 0; i < 4; i++) { sha1_tick(sha); crc_tick(crc); }
    sha->rst_n = 1;
    crc->rst_n = 1;
    sha1_tick(sha);
    crc_tick(crc);

    // 1. Standard NIST SHA-1 vectors
    const char *nist_msgs[] = {
        "",
        "abc",
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"
    };
    for (const char *s : nist_msgs) {
        if (!test_sha1_msg(sha, (const uint8_t *)s, std::strlen(s), false, false, nullptr) ||
            !test_sha1_msg(sha, (const uint8_t *)s, std::strlen(s), true,  false, nullptr) ||
            !test_sha1_msg(sha, (const uint8_t *)s, std::strlen(s), true,  true,  nullptr)) {
            return 1;
        }
    }
    std::printf("[PASS] SHA-1 NIST standard vectors (empty, 3B, 56B boundary, 112B multi-block)\n");

    // 2. Exhaustive boundary sweep: lengths 0..135 bytes (both finish modes)
    std::vector<uint8_t> sweep(136);
    for (size_t i = 0; i < sweep.size(); i++) sweep[i] = (uint8_t)((i * 37 + 11) & 0xFF);
    for (size_t len = 0; len <= 135; len++) {
        if (!test_sha1_msg(sha, sweep.data(), len, (len & 1) != 0, (len % 3) == 0, nullptr)) {
            return 1;
        }
    }
    std::printf("[PASS] SHA-1 exhaustive length sweep 0..135 bytes (all padding boundaries)\n");

    // 3. Full CHD hunk throughput test (4 x 19,584 = 78,336 bytes)
    std::vector<uint8_t> chd_stream(4 * 19584);
    uint32_t rng = 0xCAFEBABEU;
    for (size_t i = 0; i < chd_stream.size(); i++) {
        rng = rng * 1664525U + 1013904223U;
        chd_stream[i] = (uint8_t)(rng >> 24);
    }
    uint64_t cyc = 0;
    if (!test_sha1_msg(sha, chd_stream.data(), chd_stream.size(), true, false, &cyc)) {
        return 1;
    }
    double mbps_at_100mhz = ((double)chd_stream.size() / (double)cyc) * 100.0;
    std::printf("[PASS] SHA-1 4-hunk CHD stream (%zu bytes) in %llu cycles (%.2f MB/s @ 100 MHz)\n",
                chd_stream.size(), (unsigned long long)cyc, mbps_at_100mhz);

    // 4. CCITT CRC-16 verification (standard check value 0x29B1 + 19,584-byte CHD hunk)
    const char *crc_check = "123456789";
    if (!test_crc16_msg(crc, (const uint8_t *)crc_check, 9) || crc->crc != 0x29B1) {
        std::fprintf(stderr, "[FAIL] CRC16 check value failed (got 0x%04X)\n", (unsigned)crc->crc);
        return 1;
    }
    if (!test_crc16_msg(crc, chd_stream.data(), 19584) ||
        !test_crc16_msg(crc, sweep.data(), 0)) {
        return 1;
    }
    std::printf("[PASS] CCITT CRC-16 (0x29B1 check value + 0B + 19,584B CHD hunk, 100 MB/s @ 100 MHz)\n");

    delete sha;
    delete crc;
    std::printf("ALL SHA-1 & CRC-16 VERILATOR TESTS PASSED!\n");
    return 0;
}
