# =============================================================================
# Root Makefile (designed to execute inside the Docker toolchain container
# via ./scripts/build.sh <target>)
# =============================================================================

JOBS          ?= $(shell nproc)
VERSION       ?= 1.9
FPGA_DIR      := fpga
FPGA_PROJECT  := chd_accel
FPGA_SDRAM_REV:= chd_accel_sdram
SW_DIR        := sw
SIM_DIR       := sim
DIST_DIR      := dist
RELEASE_ZIP   := $(DIST_DIR)/mister-chd-accel-v$(VERSION).zip

CROSS_COMPILE ?= arm-linux-gnueabihf-
ARM_CC        := $(CROSS_COMPILE)gcc
ARM_CXX       := $(CROSS_COMPILE)g++

.PHONY: all fpga arm sim package release clean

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
	@echo ">>> [ARM] Cross-compiling host software with $(ARM_CC)..."
	@if [ -f "$(SW_DIR)/CMakeLists.txt" ]; then \
		mkdir -p "$(SW_DIR)/build"; \
		cd "$(SW_DIR)/build" && cmake -GNinja \
			-DCMAKE_SYSTEM_NAME=Linux \
			-DCMAKE_SYSTEM_PROCESSOR=arm \
			-DCMAKE_C_COMPILER="$(ARM_CC)" \
			-DCMAKE_CXX_COMPILER="$(ARM_CXX)" \
			-DCMAKE_BUILD_TYPE=Release .. && \
		ninja -j"$(JOBS)"; \
	elif [ -f "$(SW_DIR)/Makefile" ]; then \
		$(MAKE) -C "$(SW_DIR)" CROSS_COMPILE="$(CROSS_COMPILE)" -j"$(JOBS)"; \
	else \
		echo "    (No $(SW_DIR)/CMakeLists.txt or Makefile yet — see docs/DEVELOPMENT_ROADMAP.md Phase 1)"; \
	fi

host-sw:
	@echo ">>> [HOST] Compiling native x86_64 sw binaries for golden tests..."
	@mkdir -p "$(SW_DIR)/build_host"
	@cd "$(SW_DIR)/build_host" && cmake -GNinja -DCMAKE_BUILD_TYPE=Release .. && ninja -j"$(JOBS)"

# -----------------------------------------------------------------------------
# 3. Cyclone V FPGA Compilation (Quartus Prime Lite 17.0.2 -> .rbf)
# -----------------------------------------------------------------------------
# Preload system libudev to prevent Quartus 17.0 sys_cpt realloc() crash in Docker
QUARTUS_ENV := LD_PRELOAD=/lib/x86_64-linux-gnu/libudev.so.1

fpga:
	@echo ">>> [FPGA] Compiling $(FPGA_DIR)/$(FPGA_PROJECT).qpf (standard + SDRAM revisions) with Quartus..."
	@if [ -f "$(FPGA_DIR)/$(FPGA_PROJECT).qpf" ]; then \
		cd "$(FPGA_DIR)" && \
		$(QUARTUS_ENV) quartus_sh --flow compile "$(FPGA_PROJECT)" -c "$(FPGA_PROJECT)" && \
		if [ -f "output_files/$(FPGA_PROJECT).sof" ]; then \
			echo ">>> [FPGA] Converting $(FPGA_PROJECT).sof to .rbf..."; \
			$(QUARTUS_ENV) quartus_cpf -c -o bitstream_compression=on \
				"output_files/$(FPGA_PROJECT).sof" "output_files/$(FPGA_PROJECT).rbf"; \
		fi && \
		if [ -f "$(FPGA_SDRAM_REV).qsf" ]; then \
			echo ">>> [FPGA] Compiling SDRAM deep-chain revision $(FPGA_SDRAM_REV)..."; \
			$(QUARTUS_ENV) quartus_sh --flow compile "$(FPGA_PROJECT)" -c "$(FPGA_SDRAM_REV)" && \
			if [ -f "output_files/$(FPGA_SDRAM_REV).sof" ]; then \
				echo ">>> [FPGA] Converting $(FPGA_SDRAM_REV).sof to .rbf..."; \
				$(QUARTUS_ENV) quartus_cpf -c -o bitstream_compression=on \
					"output_files/$(FPGA_SDRAM_REV).sof" "output_files/$(FPGA_SDRAM_REV).rbf"; \
			fi; \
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
	@if [ -f "$(SW_DIR)/scripts/chd_ripper.sh" ]; then \
		cp "$(SW_DIR)/scripts/chd_ripper.sh" "$(DIST_DIR)/chd_ripper.sh"; \
		chmod +x "$(DIST_DIR)/chd_ripper.sh"; \
	fi
	@if [ -f "$(SW_DIR)/scripts/chd_watcher.sh" ]; then \
		cp "$(SW_DIR)/scripts/chd_watcher.sh" "$(DIST_DIR)/.chd_accel/chd_watcher.sh"; \
		chmod +x "$(DIST_DIR)/.chd_accel/chd_watcher.sh"; \
	fi
	@if [ -f "$(SW_DIR)/scripts/chd_lookup.py" ]; then \
		cp "$(SW_DIR)/scripts/chd_lookup.py" "$(DIST_DIR)/.chd_accel/chd_lookup.py"; \
		chmod +x "$(DIST_DIR)/.chd_accel/chd_lookup.py"; \
	fi
	@if [ -f "$(SW_DIR)/build/chd_probe" ]; then \
		cp "$(SW_DIR)/build/chd_probe" "$(DIST_DIR)/.chd_accel/"; \
	fi
	@if [ -f "$(SW_DIR)/build/mister-chd-accel" ]; then \
		cp "$(SW_DIR)/build/mister-chd-accel" "$(DIST_DIR)/.chd_accel/"; \
	fi
	@if [ -f "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).rbf" ]; then \
		cp "$(FPGA_DIR)/output_files/$(FPGA_PROJECT).rbf" "$(DIST_DIR)/.chd_accel/chd_accel.rbf"; \
	fi
	@if [ -f "$(FPGA_DIR)/output_files/$(FPGA_SDRAM_REV).rbf" ]; then \
		cp "$(FPGA_DIR)/output_files/$(FPGA_SDRAM_REV).rbf" "$(DIST_DIR)/.chd_accel/chd_accel_sdram.rbf"; \
	fi
	@if [ -f "LICENSE" ]; then \
		cp "LICENSE" "$(DIST_DIR)/.chd_accel/LICENSE"; \
	fi
	@if [ -f "THIRD_PARTY_LICENSES.txt" ]; then \
		cp "THIRD_PARTY_LICENSES.txt" "$(DIST_DIR)/.chd_accel/THIRD_PARTY_LICENSES.txt"; \
	fi
	@echo ">>> [PACKAGE] Done. Contents of $(DIST_DIR)/:"
	@find "$(DIST_DIR)" -maxdepth 3 -ls

# -----------------------------------------------------------------------------
# 5. Build MiSTer SD-Root GitHub Release Archive (unzip to /media/fat/)
# -----------------------------------------------------------------------------
release: package
	@echo ">>> [RELEASE] Building MiSTer SD-root release zip: $(RELEASE_ZIP) ..."
	@rm -f "$(RELEASE_ZIP)"
	@python3 -c 'import os, zipfile; \
		dist = "$(DIST_DIR)"; out = "$(RELEASE_ZIP)"; \
		zf = zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9); \
		add = lambda src, arc: zf.write(src, arc) if os.path.isfile(src) else None; \
		add(os.path.join(dist, "chd_converter.sh"), "Scripts/chd_converter.sh"); \
		add(os.path.join(dist, "chd_ripper.sh"), "Scripts/chd_ripper.sh"); \
		acc = os.path.join(dist, ".chd_accel"); \
		[add(os.path.join(acc, f), "Scripts/.chd_accel/" + f) for f in sorted(os.listdir(acc)) if os.path.isfile(os.path.join(acc, f))]; \
		add(os.path.join(acc, "chd_accel.rbf"), "_Utility/chd_accel.rbf"); \
		zf.close(); \
		zf = zipfile.ZipFile(out, "r"); \
		[print(f"  {i.file_size:10d}  {i.filename}") for i in zf.infolist()]; \
		zf.close()'
	@sha256sum "$(RELEASE_ZIP)"
	@echo ">>> [RELEASE] Ready to upload: $(RELEASE_ZIP)"

# -----------------------------------------------------------------------------
# 6. Clean
# -----------------------------------------------------------------------------
clean:
	rm -rf "$(DIST_DIR)" "$(SW_DIR)/build" "$(SIM_DIR)/obj_dir" \
		"$(FPGA_DIR)/output_files" "$(FPGA_DIR)/db" "$(FPGA_DIR)/incremental_db"
