// =============================================================================
// tb_flac_enc.cpp — Verilator + dr_flac Bit-Exact Verification for flac_enc.sv
//
// Tests 6 diverse Redbook CD 44.1kHz stereo blocks (silence, pure sine, musical
// stereo mix, mono-with-noise, white noise VERBATIM fallback, extreme +/-32768
// impulses, plus 2-frame CHD 8-sector hunk concatenation) and decodes every
// frame through libchdr's own dr_flac decoder to verify 100% sample-for-sample
// bit-exactness, CRC-8, and CRC-16!
// =============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define DR_FLAC_IMPLEMENTATION
#include "dr_libs/dr_flac.h"

#include "Vflac_enc.h"
#include "verilated.h"

static constexpr int BLOCK_SAMPLES = 2352;

static void step(Vflac_enc *dut) {
    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

static std::vector<uint8_t> make_flac_stream_header(uint64_t total_samples) {
    // Minimal valid 42-byte fLaC + STREAMINFO metadata block (44100 Hz, 2ch, 16-bit, bs=2352)
    std::vector<uint8_t> h(42, 0);
    h[0] = 'f'; h[1] = 'L'; h[2] = 'a'; h[3] = 'C';
    h[4] = 0x80; // last metadata block = 1, type = 0 (STREAMINFO)
    h[5] = 0x00; h[6] = 0x00; h[7] = 0x22; // length = 34 bytes
    // min/max blocksize = 2352 (0x0930)
    h[8]  = 0x09; h[9]  = 0x30;
    h[10] = 0x09; h[11] = 0x30;
    // min/max framesize = 0 (unknown)
    // bytes 18..25: sample_rate(20b)=44100, channels-1(3b)=1, bps-1(5b)=15, total_samples(36b)
    uint64_t packed = ((uint64_t)44100ULL << 44) | (1ULL << 41) | (15ULL << 36) | (total_samples & 0xFFFFFFFFFULL);
    for (int i = 0; i < 8; i++) {
        h[18 + i] = (uint8_t)((packed >> (56 - i * 8)) & 0xFFU);
    }
    return h;
}

static std::vector<uint8_t> encode_frame(Vflac_enc *dut,
                                         const std::vector<int16_t> &interleaved,
                                         uint8_t frame_num,
                                         uint64_t &cycles_out) {
    // Load 2,352 stereo samples into input BRAM
    for (int i = 0; i < BLOCK_SAMPLES; i++) {
        uint16_t l = (uint16_t)interleaved[i * 2 + 0];
        uint16_t r = (uint16_t)interleaved[i * 2 + 1];
        dut->in_wr_en   = 1;
        dut->in_wr_addr = i;
        dut->in_wr_data = ((uint32_t)l << 16) | (uint32_t)r;
        step(dut);
    }
    dut->in_wr_en = 0;

    dut->frame_num = frame_num;
    dut->start     = 1;
    step(dut);
    dut->start     = 0;

    uint64_t cyc = 0;
    while (!dut->done && cyc < 500000ULL) {
        step(dut);
        cyc++;
    }
    if (!dut->done) {
        std::fprintf(stderr, "[FAIL] flac_enc timed out!\n");
        std::exit(1);
    }
    cycles_out = cyc;

    uint16_t len = dut->out_len;
    std::vector<uint8_t> out(len);
    for (uint16_t i = 0; i < len; i++) {
        dut->out_rd_addr = i;
        step(dut);
        out[i] = dut->out_rd_data;
    }
    return out;
}

static bool verify_case(Vflac_enc *dut, const char *name,
                        const std::vector<int16_t> &pcm, int num_frames) {
    std::vector<uint8_t> stream = make_flac_stream_header((uint64_t)num_frames * BLOCK_SAMPLES);
    size_t raw_bytes = (size_t)num_frames * BLOCK_SAMPLES * 4;
    size_t flac_bytes = 0;
    uint64_t total_cyc = 0;

    for (int f = 0; f < num_frames; f++) {
        std::vector<int16_t> slice(pcm.begin() + f * BLOCK_SAMPLES * 2,
                                   pcm.begin() + (f + 1) * BLOCK_SAMPLES * 2);
        uint64_t cyc = 0;
        std::vector<uint8_t> frame = encode_frame(dut, slice, (uint8_t)f, cyc);
        flac_bytes += frame.size();
        total_cyc  += cyc;
        stream.insert(stream.end(), frame.begin(), frame.end());
    }

    drflac *dec = drflac_open_memory(stream.data(), stream.size(), NULL);
    if (!dec) {
        std::fprintf(stderr, "[FAIL] %s: drflac_open_memory failed (flac_bytes=%zu)\n", name, flac_bytes);
        return false;
    }

    std::vector<int16_t> decoded((size_t)num_frames * BLOCK_SAMPLES * 2, 0);
    drflac_uint64 got = drflac_read_pcm_frames_s16(dec, (drflac_uint64)num_frames * BLOCK_SAMPLES, decoded.data());
    drflac_close(dec);

    if (got != (drflac_uint64)num_frames * BLOCK_SAMPLES) {
        std::fprintf(stderr, "[FAIL] %s: dr_flac decoded %llu frames (expected %d)\n",
                     name, (unsigned long long)got, num_frames * BLOCK_SAMPLES);
        return false;
    }

    for (size_t i = 0; i < decoded.size(); i++) {
        if (decoded[i] != pcm[i]) {
            std::fprintf(stderr, "[FAIL] %s: sample mismatch at idx %zu (frame %zu ch %zu): got %d exp %d\n",
                         name, i, i / 2, i % 2, decoded[i], pcm[i]);
            return false;
        }
    }

    double pct  = 100.0 * (double)flac_bytes / (double)raw_bytes;
    double mbps = ((double)raw_bytes / (double)total_cyc) * 100.0;
    std::printf("[PASS] %-28s | %5zu B -> %5zu B (%5.1f%%) | %6llu cyc (%5.1f MB/s @ 100MHz)\n",
                name, raw_bytes, flac_bytes, pct, (unsigned long long)total_cyc, mbps);
    return true;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    Vflac_enc *dut = new Vflac_enc;

    dut->reset       = 1;
    dut->in_wr_en    = 0;
    dut->in_wr_addr  = 0;
    dut->in_wr_data  = 0;
    dut->start       = 0;
    dut->frame_num   = 0;
    dut->out_rd_addr = 0;
    for (int i = 0; i < 6; i++) step(dut);
    dut->reset = 0;
    step(dut);

    bool ok = true;

    // 1. All-zero silence (CONSTANT path)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2, 0);
        ok &= verify_case(dut, "silence_const", pcm, 1);
    }

    // 2. Non-zero constant DC offset
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        for (int i = 0; i < BLOCK_SAMPLES; i++) {
            pcm[i * 2 + 0] = 12345;
            pcm[i * 2 + 1] = -23456;
        }
        ok &= verify_case(dut, "dc_offset_const", pcm, 1);
    }

    // 3. Smooth musical 44.1kHz stereo chord (Mid/Side + Fixed order 3/4)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        for (int i = 0; i < BLOCK_SAMPLES; i++) {
            double t = (double)i / 44100.0;
            double base = 12000.0 * std::sin(2.0 * M_PI * 440.0 * t)
                        +  6000.0 * std::sin(2.0 * M_PI * 659.25 * t)
                        +  3000.0 * std::sin(2.0 * M_PI * 880.0 * t);
            double diff =  1500.0 * std::sin(2.0 * M_PI * 220.0 * t);
            pcm[i * 2 + 0] = (int16_t)(base + diff);
            pcm[i * 2 + 1] = (int16_t)(base - diff);
        }
        ok &= verify_case(dut, "stereo_music_chord", pcm, 1);
    }

    // 4. Hard-panned dynamic audio with sudden transient spike
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        uint32_t rng = 0x13579BDFU;
        for (int i = 0; i < BLOCK_SAMPLES; i++) {
            double t = (double)i / 44100.0;
            rng = rng * 1664525U + 1013904223U;
            int16_t l = (int16_t)(16000.0 * std::sin(2.0 * M_PI * 330.0 * t) + ((int16_t)(rng >> 16) / 16));
            int16_t r = (i == 700) ? 32767 : (i == 701) ? -32768 : (int16_t)(l / 3);
            pcm[i * 2 + 0] = l;
            pcm[i * 2 + 1] = r;
        }
        ok &= verify_case(dut, "transient_spike_audio", pcm, 1);
    }

    // 5. Pure random white noise (VERBATIM fallback path)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        uint32_t rng = 0xCAFEBABEU;
        for (size_t i = 0; i < pcm.size(); i++) {
            rng = rng * 1664525U + 1013904223U;
            pcm[i] = (int16_t)(rng >> 16);
        }
        ok &= verify_case(dut, "white_noise_verbatim", pcm, 1);
    }

    // 6. Worst-case alternating +/-32768 impulses (21-bit residual stress test!)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        for (int i = 0; i < BLOCK_SAMPLES; i++) {
            pcm[i * 2 + 0] = (i & 1) ? 32767 : -32768;
            pcm[i * 2 + 1] = (i & 1) ? -32768 : 32767;
        }
        ok &= verify_case(dut, "extreme_fullscale_alt", pcm, 1);
    }

    // 7. Full 8-sector CHD cdfl hunk (2 consecutive frames: frame_num 0 and 1, 18,816 B)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2 * 2);
        uint32_t rng = 0x42424242U;
        for (int i = 0; i < BLOCK_SAMPLES * 2; i++) {
            double t = (double)i / 44100.0;
            rng = rng * 1664525U + 1013904223U;
            double env = 0.5 + 0.5 * std::sin(2.0 * M_PI * 3.0 * t);
            double sig = env * (18000.0 * std::sin(2.0 * M_PI * 110.0 * t)
                              +  9000.0 * std::sin(2.0 * M_PI * 523.25 * t)
                              +  4000.0 * std::sin(2.0 * M_PI * 1318.5 * t));
            int16_t n = (int16_t)((int32_t)(int16_t)(rng >> 16) / 32);
            pcm[i * 2 + 0] = (int16_t)(sig + n);
            pcm[i * 2 + 1] = (int16_t)(sig * 0.9 - n);
        }
        ok &= verify_case(dut, "chd_8frame_hunk_2x2352", pcm, 2);
    }

    // 8. Rich multi-harmonic Redbook CD music (LPC-12 showcase: 6 formants 220..6800 Hz + light noise)
    {
        std::vector<int16_t> pcm(BLOCK_SAMPLES * 2);
        uint32_t rng = 0x9E3779B9U;
        for (int i = 0; i < BLOCK_SAMPLES; i++) {
            double t = (double)i / 44100.0;
            rng = rng * 1664525U + 1013904223U;
            double m = 9000.0 * std::sin(2.0 * M_PI *  261.63 * t)
                     + 7000.0 * std::sin(2.0 * M_PI * 1046.50 * t)
                     + 5500.0 * std::sin(2.0 * M_PI * 2349.32 * t)
                     + 4200.0 * std::sin(2.0 * M_PI * 4186.01 * t)
                     + 3000.0 * std::sin(2.0 * M_PI * 6592.55 * t);
            double s = 2200.0 * std::sin(2.0 * M_PI * 1760.00 * t)
                     + 1600.0 * std::sin(2.0 * M_PI * 3520.00 * t);
            int16_t n = (int16_t)((int32_t)(int16_t)(rng >> 16) / 64);
            pcm[i * 2 + 0] = (int16_t)(m + s + n);
            pcm[i * 2 + 1] = (int16_t)(m - s - n);
        }
        ok &= verify_case(dut, "redbook_formants_lpc12", pcm, 1);
    }

    delete dut;
    if (!ok) return 1;
    std::printf("ALL FLAC_ENC VERILATOR + DR_FLAC BIT-EXACT TESTS PASSED!\n");
    return 0;
}
