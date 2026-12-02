# =============================================================================
# sim/Makefile — Verilator RTL Simulation Suite (runs inside Docker container)
# Compatible with Verilator 3.9+ (Ubuntu 18.04) through 5.x.
# =============================================================================

VERILATOR ?= verilator
OBJ_DIR   := obj_dir
RTL_DIR   := ../fpga/rtl
SW_DIR    := ../sw
ZSTD_DIR  := $(SW_DIR)/third_party/zstd/lib

ZSTD_SRCS := $(wildcard $(ZSTD_DIR)/common/*.c $(ZSTD_DIR)/compress/*.c $(ZSTD_DIR)/decompress/*.c)
ZSTD_LIB  := $(OBJ_DIR)/zstd_lib/libzstd.a

.PHONY: all test_mailbox test_hash_crc test_zstd_lane test_sdram_chains test_flac_enc test_accel_dma clean

all: test_mailbox test_hash_crc test_zstd_lane test_sdram_chains test_flac_enc test_accel_dma

test_mailbox:
	@echo ">>> [SIM] Building & running chd_mailbox_ddr Verilator testbench..."
	mkdir -p $(OBJ_DIR)/mailbox
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-Mdir $(OBJ_DIR)/mailbox \
		--top-module chd_mailbox_ddr \
		$(RTL_DIR)/chd_mailbox_ddr.sv \
		$(CURDIR)/tb_mailbox.cpp
	$(MAKE) -C $(OBJ_DIR)/mailbox -f Vchd_mailbox_ddr.mk Vchd_mailbox_ddr
	./$(OBJ_DIR)/mailbox/Vchd_mailbox_ddr

test_hash_crc:
	@echo ">>> [SIM] Building & running sha1_stream + crc16_ccitt Verilator testbench..."
	mkdir -p $(OBJ_DIR)/crc16 $(OBJ_DIR)/hash_crc
	$(VERILATOR) --cc -Wall -Wno-DECLFILENAME \
		-Mdir $(OBJ_DIR)/crc16 \
		--top-module crc16_ccitt \
		$(RTL_DIR)/crc16_ccitt.sv
	$(MAKE) -C $(OBJ_DIR)/crc16 -f Vcrc16_ccitt.mk Vcrc16_ccitt__ALL.a
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-Mdir $(OBJ_DIR)/hash_crc \
		--top-module sha1_stream \
		-CFLAGS "-I$(CURDIR)/$(OBJ_DIR)/crc16" \
		-LDFLAGS "$(CURDIR)/$(OBJ_DIR)/crc16/Vcrc16_ccitt__ALL.a" \
		$(RTL_DIR)/sha1_stream.sv \
		$(CURDIR)/tb_hash_crc.cpp \
		$(CURDIR)/$(SW_DIR)/src/sha1.c
	$(MAKE) -C $(OBJ_DIR)/hash_crc -f Vsha1_stream.mk Vsha1_stream
	./$(OBJ_DIR)/hash_crc/Vsha1_stream

$(ZSTD_LIB): $(ZSTD_SRCS)
	@echo ">>> [SIM] Building libzstd static library for golden Zstd RTL verification..."
	mkdir -p $(OBJ_DIR)/zstd_lib
	for src in $(ZSTD_SRCS); do \
		obj="$(OBJ_DIR)/zstd_lib/$$(basename $$src .c).o"; \
		gcc -O2 -DZSTD_DISABLE_ASM=1 -I$(ZSTD_DIR) -I$(ZSTD_DIR)/common -c "$$src" -o "$$obj" || exit 1; \
	done
	ar rcs $(ZSTD_LIB) $(OBJ_DIR)/zstd_lib/*.o

test_zstd_lane: $(ZSTD_LIB)
	@echo ">>> [SIM] Building & running zstd_lane Verilator + libzstd testbench..."
	mkdir -p $(OBJ_DIR)/zstd_lane
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-I$(RTL_DIR) \
		-Mdir $(OBJ_DIR)/zstd_lane \
		--top-module zstd_lane \
		-CFLAGS "-O2 -I$(CURDIR)/$(ZSTD_DIR)" \
		-LDFLAGS "$(CURDIR)/$(ZSTD_LIB)" \
		$(RTL_DIR)/zstd_in_ram.sv \
		$(RTL_DIR)/zstd_huf_enc.sv \
		$(RTL_DIR)/zstd_seq_fse.sv \
		$(RTL_DIR)/zstd_lane.sv \
		$(CURDIR)/tb_zstd_lane.cpp
	$(MAKE) -C $(OBJ_DIR)/zstd_lane -f Vzstd_lane.mk Vzstd_lane
	./$(OBJ_DIR)/zstd_lane/Vzstd_lane

test_sdram_chains: $(ZSTD_LIB)
	@echo ">>> [SIM] Building & running sdram_ctrl + sdram_hash_arb + zstd_lane(SDRAM) Verilator testbench..."
	mkdir -p $(OBJ_DIR)/sdram_chains
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-I$(RTL_DIR) \
		-Mdir $(OBJ_DIR)/sdram_chains \
		--top-module sdram_chains_tb_top \
		-CFLAGS "-O2 -I$(CURDIR)/$(ZSTD_DIR)" \
		-LDFLAGS "$(CURDIR)/$(ZSTD_LIB)" \
		$(RTL_DIR)/sdram_ctrl.sv \
		$(RTL_DIR)/sdram_hash_arb.sv \
		$(RTL_DIR)/zstd_in_ram.sv \
		$(RTL_DIR)/zstd_huf_enc.sv \
		$(RTL_DIR)/zstd_seq_fse.sv \
		$(RTL_DIR)/zstd_lane.sv \
		$(CURDIR)/sdram_chains_tb_top.sv \
		$(CURDIR)/tb_sdram_chains.cpp
	$(MAKE) -C $(OBJ_DIR)/sdram_chains -f Vsdram_chains_tb_top.mk Vsdram_chains_tb_top
	./$(OBJ_DIR)/sdram_chains/Vsdram_chains_tb_top

test_flac_enc:
	@echo ">>> [SIM] Building & running flac_enc Verilator + dr_flac bit-exact testbench..."
	mkdir -p $(OBJ_DIR)/flac_enc
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-I$(RTL_DIR) \
		-Mdir $(OBJ_DIR)/flac_enc \
		--top-module flac_enc \
		-CFLAGS "-O2 -I$(CURDIR)/$(SW_DIR)/third_party/libchdr/include" \
		$(RTL_DIR)/flac_enc.sv \
		$(CURDIR)/tb_flac_enc.cpp
	$(MAKE) -C $(OBJ_DIR)/flac_enc -f Vflac_enc.mk Vflac_enc
	./$(OBJ_DIR)/flac_enc/Vflac_enc

test_accel_dma: $(ZSTD_LIB)
	@echo ">>> [SIM] Building & running 4-lane chd_accel_dma Verilator + libzstd + dr_flac testbench..."
	mkdir -p $(OBJ_DIR)/accel_dma
	$(VERILATOR) --cc --exe -Wall -Wno-DECLFILENAME \
		-I$(RTL_DIR) \
		-Mdir $(OBJ_DIR)/accel_dma \
		--top-module chd_accel_dma \
		-CFLAGS "-O2 -I$(CURDIR)/$(ZSTD_DIR) -I$(CURDIR)/$(SW_DIR)/third_party/libchdr/include" \
		-LDFLAGS "$(CURDIR)/$(ZSTD_LIB)" \
		$(RTL_DIR)/zstd_in_ram.sv \
		$(RTL_DIR)/zstd_huf_enc.sv \
		$(RTL_DIR)/zstd_seq_fse.sv \
		$(RTL_DIR)/sdram_hash_arb.sv \
		$(RTL_DIR)/zstd_lane.sv \
		$(RTL_DIR)/flac_enc.sv \
		$(RTL_DIR)/sha1_stream.sv \
		$(RTL_DIR)/crc16_ccitt.sv \
		$(RTL_DIR)/chd_accel_dma.sv \
		$(CURDIR)/tb_accel_dma.cpp \
		$(CURDIR)/$(SW_DIR)/src/sha1.c
	$(MAKE) -C $(OBJ_DIR)/accel_dma -f Vchd_accel_dma.mk Vchd_accel_dma
	./$(OBJ_DIR)/accel_dma/Vchd_accel_dma

clean:
	rm -rf $(OBJ_DIR)
