# =============================================================================
# Root Makefile (designed to execute inside the Docker toolchain container
# via ./scripts/build.sh <target>)
# =============================================================================

JOBS          ?= $(shell nproc)
FPGA_DIR      := fpga
FPGA_PROJECT  := chd_accel
SW_DIR        := sw
SIM_DIR       := sim
DIST_DIR      := dist

CROSS_COMPILE ?= arm-linux-gnueabihf-
ARM_CC        := $(CROSS_COMPILE)gcc
ARM_CXX       := $(CROSS_COMPILE)g++

.PHONY: all fpga arm sim package clean

all: sim arm fpga package

# -----------------------------------------------------------------------------
# 1. RTL Simulation (Verilator / Icarus Verilog)
# -----------------------------------------------------------------------------
sim:
	@echo ">>> [SIM] Checking RTL simulation suite..."
	@if [ -f "$(SIM_DIR)/Makefile" ]; then \
		$(MAKE) -C "$(SIM_DIR)" -j"$(JOBS)"; \
	else \
		echo "    (No $(SIM_DIR)/Makefile yet — see docs/DEVELOPMENT_ROADMAP.md Phase 2)"; \
	fi

# -----------------------------------------------------------------------------
# 2. ARM Linux Host Software (DE10-Nano Cortex-A9 HPS)
# -----------------------------------------------------------------------------
arm:
	@echo ">>> [ARM] Cross-compiling host software with $(ARM_CXX)..."
	@if [ -f "$(SW_DIR)/CMakeLists.txt" ]; then \
		mkdir -p "$(SW_DIR)/build"; \
		cd "$(SW_DIR)/build" && cmake -GNinja \
			-DCMAKE_C_COMPILER="$(ARM_CC)" \
			-DCMAKE_CXX_COMPILER="$(ARM_CXX)" .. && \
		ninja -j"$(JOBS)"; \
	elif [ -f "$(SW_DIR)/Makefile" ]; then \
		$(MAKE) -C "$(SW_DIR)" CROSS_COMPILE="$(CROSS_COMPILE)" -j"$(JOBS)"; \
	else \
		echo "    (No $(SW_DIR)/CMakeLists.txt or Makefile yet — see docs/DEVELOPMENT_ROADMAP.md Phase 1)"; \
	fi

# -----------------------------------------------------------------------------
# 3. Cyclone V FPGA Compilation (Quartus Prime Lite 17.0.2 -> .rbf)
# -----------------------------------------------------------------------------
fpga:
	@echo ">>> [FPGA] Compiling $(FPGA_DIR)/$(FPGA_PROJECT).qpf with Quartus..."
	@if [ -f "$(FPGA_DIR)/$(FPGA_PROJECT).qpf" ]; then \
		cd "$(FPGA_DIR)" && quartus_sh --flow compile "$(FPGA_PROJECT)"; \
		if [ -f "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).sof" ] && [ ! -f "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).rbf" ]; then \
			echo ">>> [FPGA] Converting .sof to .rbf..."; \
			cd "$(FPGA_DIR)" && quartus_cpf -c -o bitstream_compression=on \
				"output_files/$(FPGA_PROJECT).sof" "output_files/$(FPGA_PROJECT).rbf"; \
		fi; \
	else \
		echo "    (No $(FPGA_DIR)/$(FPGA_PROJECT).qpf yet — see docs/DEVELOPMENT_ROADMAP.md Phase 0)"; \
	fi

# -----------------------------------------------------------------------------
# 4. Stage MiSTer Deployment Bundle under dist/
# -----------------------------------------------------------------------------
package:
	@echo ">>> [PACKAGE] Staging MiSTer Scripts bundle in $(DIST_DIR)/..."
	@mkdir -p "$(DIST_DIR)/.chd_accel"
	@if [ -f "$(SW_DIR)/scripts/chd_converter.sh" ]; then \
		cp "$(SW_DIR)/scripts/chd_converter.sh" "$(DIST_DIR)/chd_converter.sh"; \
		chmod +x "$(DIST_DIR)/chd_converter.sh"; \
	fi
	@if [ -f "$(SW_DIR)/build/mister-chd-accel" ]; then \
		cp "$(SW_DIR)/build/mister-chd-accel" "$(DIST_DIR)/.chd_accel/"; \
	fi
	@if [ -f "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).rbf" ]; then \
		cp "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).rbf" "$(DIST_DIR)/.chd_accel/chd_accel.rbf"; \
	fi
	@echo ">>> [PACKAGE] Done. Contents of $(DIST_DIR)/:"
	@find "$(DIST_DIR)" -maxdepth 3 -ls

# -----------------------------------------------------------------------------
# 5. Clean
# -----------------------------------------------------------------------------
clean:
	rm -rf "$(DIST_DIR)" "$(SW_DIR)/build" "$(SIM_DIR)/obj_dir" \
		"$(FPGA_DIR)/output_files" "$(FPGA_DIR)/db" "$(FPGA_DIR)/incremental_db"
