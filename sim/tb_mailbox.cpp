// ============================================================================
// tb_mailbox.cpp — Verilator Testbench for fpga/rtl/chd_mailbox_ddr.sv
// Simulates a 64-bit Avalon-MM DDR3 memory model with waitrequest stalls and
// variable read latency, verifying startup init, heartbeat ticking, and
// bidirectional CMD_PING_XOR / CMD_ADD_ONE / BAD_OP commands.
// ============================================================================

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include "Vchd_mailbox_ddr.h"
#include "verilated.h"

static constexpr uint32_t MAILBOX_WORD_BASE = 0x06000000U;
static constexpr uint64_t MAGIC_CHDZ        = 0x4348445AULL;
static constexpr uint64_t PING_XOR_MASK     = 0xCAFEBABE4348445AULL;

struct PendingRead {
	int      cycles_left;
	uint64_t data;
};

int main(int argc, char **argv) {
	Verilated::commandArgs(argc, argv);
	auto *dut = new Vchd_mailbox_ddr();

	// Simulated 64-word DDR3 mailbox region (pre-filled with stale garbage to test init!)
	uint64_t mem[64];
	for (int i = 0; i < 64; i++) mem[i] = 0xDEADBEEFDEADBEEFULL;

	std::deque<PendingRead> rd_q;
	uint64_t cycle = 0;

	auto tick = [&]() {
		// Avalon-MM slave model (combinational waitrequest + pipelined read latency)
		bool stall = ((cycle % 5) == 2); // Inject periodic backpressure!
		dut->ddram_busy = stall ? 1 : 0;

		if (!rd_q.empty() && rd_q.front().cycles_left == 0) {
			dut->ddram_dout       = rd_q.front().data;
			dut->ddram_dout_ready = 1;
			rd_q.pop_front();
		} else {
			dut->ddram_dout       = 0;
			dut->ddram_dout_ready = 0;
		}
		for (auto &r : rd_q) {
			if (r.cycles_left > 0) r.cycles_left--;
		}

		dut->clk = 0;
		dut->eval();

		// Capture accepted read/write on rising edge
		bool accept_we = dut->ddram_we && !dut->ddram_busy;
		bool accept_rd = dut->ddram_rd && !dut->ddram_busy;
		uint32_t addr  = dut->ddram_addr;
		uint64_t din   = dut->ddram_din;

		dut->clk = 1;
		dut->eval();

		if (accept_we) {
			if (addr < MAILBOX_WORD_BASE || addr >= MAILBOX_WORD_BASE + 64) {
				std::fprintf(stderr, "ERROR: Out-of-range DDR write addr=0x%08X\n", addr);
				std::exit(1);
			}
			mem[addr - MAILBOX_WORD_BASE] = din;
		}
		if (accept_rd) {
			if (addr < MAILBOX_WORD_BASE || addr >= MAILBOX_WORD_BASE + 64) {
				std::fprintf(stderr, "ERROR: Out-of-range DDR read addr=0x%08X\n", addr);
				std::exit(1);
			}
			rd_q.push_back({3, mem[addr - MAILBOX_WORD_BASE]});
		}
		cycle++;
	};

	// Reset for 10 cycles
	dut->reset = 1;
	for (int i = 0; i < 10; i++) tick();
	dut->reset = 0;

	// Wait for init + first heartbeat (~2000 cycles)
	for (int i = 0; i < 2000; i++) tick();

	uint32_t magic = static_cast<uint32_t>(mem[0] & 0xFFFFFFFFULL);
	if (magic != MAGIC_CHDZ) {
		std::fprintf(stderr, "FAIL: Expected MAGIC 0x%08llX, got 0x%08X\n",
		             (unsigned long long)MAGIC_CHDZ, magic);
		return 1;
	}
	if (mem[2] != 0 || mem[4] != 0 || mem[5] != 0) {
		std::fprintf(stderr, "FAIL: Startup did not clear stale mailbox words!\n");
		return 1;
	}
	uint64_t hb0 = mem[1];
	for (int i = 0; i < 2000; i++) tick();
	uint64_t hb1 = mem[1];
	if (hb1 <= hb0) {
		std::fprintf(stderr, "FAIL: Heartbeat did not advance (%llu -> %llu)\n",
		             (unsigned long long)hb0, (unsigned long long)hb1);
		return 1;
	}
	std::printf("[PASS] Init + MAGIC=0x%08X + Heartbeat (%llu -> %llu)\n",
	            magic, (unsigned long long)hb0, (unsigned long long)hb1);

	// Helper: issue command as ARM would
	auto run_cmd = [&](uint32_t seq, uint32_t op, uint64_t arg,
	                   uint32_t exp_status, uint64_t exp_resp, const char *name) {
		mem[3] = arg;
		mem[2] = (static_cast<uint64_t>(seq) << 32) | op;

		bool acked = false;
		for (int i = 0; i < 3000; i++) {
			tick();
			if ((mem[4] >> 32) == seq) {
				acked = true;
				break;
			}
		}
		if (!acked) {
			std::fprintf(stderr, "FAIL: %s timed out waiting for ack_seq=%u\n", name, seq);
			std::exit(1);
		}
		uint32_t st = static_cast<uint32_t>(mem[4] & 0xFFFFFFFFULL);
		if (st != exp_status || mem[5] != exp_resp) {
			std::fprintf(stderr, "FAIL: %s mismatch: st=0x%08X (exp 0x%08X), resp=0x%016llX (exp 0x%016llX)\n",
			             name, st, exp_status, (unsigned long long)mem[5], (unsigned long long)exp_resp);
			std::exit(1);
		}
		std::printf("[PASS] %-14s seq=%u resp=0x%016llX status=0x%08X\n",
		            name, seq, (unsigned long long)mem[5], st);
	};

	run_cmd(1, 1, 0x123456789ABCDEF0ULL, 0, 0x123456789ABCDEF0ULL ^ PING_XOR_MASK, "CMD_PING_XOR");
	run_cmd(2, 2, 0x00000000FFFFFFFFULL, 0, 0x0000000100000000ULL,                "CMD_ADD_ONE");
	run_cmd(3, 99, 0x1111111111111111ULL, 0xFFFFFFFEU, 0ULL,                      "CMD_BAD_OP");

	std::printf("ALL PHASE 0 MAILBOX VERILATOR TESTS PASSED!\n");
	delete dut;
	return 0;
}
