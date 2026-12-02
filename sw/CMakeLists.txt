cmake_minimum_required(VERSION 3.10)
project(mister_chd_accel C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Enable ARM Cortex-A9 scheduling & NEON SIMD across all targets (zstd, libchdr, FLAC, app)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
    add_compile_options(-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard)
endif()

# -----------------------------------------------------------------------------
# 1. Full Zstd 1.5.7 static library (compressor + decompressor)
#    Named `zstd` so libchdr automatically links against it via `if(NOT TARGET zstd)`
# -----------------------------------------------------------------------------
file(GLOB ZSTD_COMMON_SRCS   "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/common/*.c")
file(GLOB ZSTD_COMPRESS_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/compress/*.c")
file(GLOB ZSTD_DECOMP_SRCS   "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/decompress/*.c")

add_library(zstd STATIC
    ${ZSTD_COMMON_SRCS}
    ${ZSTD_COMPRESS_SRCS}
    ${ZSTD_DECOMP_SRCS}
)
target_include_directories(zstd PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/common"
)
target_compile_definitions(zstd PRIVATE ZSTD_DISABLE_ASM=1)
set_target_properties(zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)

# -----------------------------------------------------------------------------
# 2. libchdr static library (with bundled miniz deflate+inflate & lzma)
# -----------------------------------------------------------------------------
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(WITH_SYSTEM_ZLIB OFF CACHE BOOL "" FORCE)
set(WITH_SYSTEM_ZSTD OFF CACHE BOOL "" FORCE)
set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
set(CHDR_WANT_RAW_DATA_SECTOR ON CACHE BOOL "" FORCE)
set(CHDR_WANT_SUBCODE ON CACHE BOOL "" FORCE)
set(CHDR_VERIFY_BLOCK_CRC ON CACHE BOOL "" FORCE)
set(MINIZ_DEFLATE_APIS ON CACHE BOOL "" FORCE)

add_subdirectory(third_party/libchdr EXCLUDE_FROM_ALL)

# -----------------------------------------------------------------------------
# 3. libFLAC 1.4.3 static library (for cdfl Redbook audio encoding)
#    Built directly here for CMake 3.10 compatibility and zero external deps.
# -----------------------------------------------------------------------------
set(FLAC_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flac/src/libFLAC")
add_library(FLAC STATIC
    "${FLAC_SRC_DIR}/bitmath.c"
    "${FLAC_SRC_DIR}/bitreader.c"
    "${FLAC_SRC_DIR}/bitwriter.c"
    "${FLAC_SRC_DIR}/cpu.c"
    "${FLAC_SRC_DIR}/crc.c"
    "${FLAC_SRC_DIR}/fixed.c"
    "${FLAC_SRC_DIR}/float.c"
    "${FLAC_SRC_DIR}/format.c"
    "${FLAC_SRC_DIR}/lpc.c"
    "${FLAC_SRC_DIR}/md5.c"
    "${FLAC_SRC_DIR}/memory.c"
    "${FLAC_SRC_DIR}/metadata_iterators.c"
    "${FLAC_SRC_DIR}/metadata_object.c"
    "${FLAC_SRC_DIR}/stream_decoder.c"
    "${FLAC_SRC_DIR}/stream_encoder.c"
    "${FLAC_SRC_DIR}/stream_encoder_framing.c"
    "${FLAC_SRC_DIR}/window.c"
)
target_include_directories(FLAC
    PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flac/include"
    PRIVATE "${FLAC_SRC_DIR}/include"
)
target_compile_definitions(FLAC PRIVATE
    PACKAGE_VERSION="1.4.3"
    FLAC__NO_DLL=1
    FLAC__NO_ASM=1
    FLAC__HAS_OGG=0
    CPU_IS_BIG_ENDIAN=0
    HAVE_STDINT_H=1
    HAVE_INTTYPES_H=1
    HAVE_BYTESWAP_H=1
    HAVE_SYS_PARAM_H=1
    HAVE_LROUND=1
    HAVE_FSEEKO=1
    _FILE_OFFSET_BITS=64
)
target_compile_options(FLAC PRIVATE -O3)
set_target_properties(FLAC PROPERTIES POSITION_INDEPENDENT_CODE ON)

# -----------------------------------------------------------------------------
# 4. Hardware Probe & Phase 3 On-Device Self-Test Binary (`chd_probe`)
# -----------------------------------------------------------------------------
add_executable(chd_probe
    src/chd_probe.c
    src/accel_backend.c
)
target_compile_definitions(chd_probe PRIVATE _FILE_OFFSET_BITS=64 _FORTIFY_SOURCE=2)
target_compile_options(chd_probe PRIVATE -O2 -Wall -Wextra -Wformat -Wformat-security -fstack-protector-strong -fPIE)
target_include_directories(chd_probe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(chd_probe PRIVATE zstd pthread)
set_target_properties(chd_probe PROPERTIES LINK_FLAGS "-pie -Wl,-z,relro,-z,now")

# -----------------------------------------------------------------------------
# 5. Phase 1 CHD Converter + Bottleneck Telemetry + HDMI/Gamepad TUI
# -----------------------------------------------------------------------------
add_executable(mister-chd-accel
    src/main.c
    src/sha1.c
    src/telemetry.c
    src/accel_backend.c
    src/fpga_fb.c
    src/cue_parser.c
    src/cd_ripper.c
    src/disc_id.c
    src/chd_writer.c
    src/chd_extract.c
    src/tui.c
)
target_compile_definitions(mister-chd-accel PRIVATE _FILE_OFFSET_BITS=64 _FORTIFY_SOURCE=2)
target_compile_options(mister-chd-accel PRIVATE -O3 -Wall -Wextra -Wformat -Wformat-security -fstack-protector-strong -fPIE)
set_target_properties(mister-chd-accel PROPERTIES LINK_FLAGS "-pie -Wl,-z,relro,-z,now")
target_include_directories(mister-chd-accel PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/deps/miniz-3.1.2"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flac/include"
)
target_link_libraries(mister-chd-accel PRIVATE
    chdr-static
    zstd
    miniz
    FLAC
    m
    pthread
)

# -----------------------------------------------------------------------------
# 6. Host Security & Compression/I/O Regression Test Binary (`test_security`)
# -----------------------------------------------------------------------------
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(test_security
        tests/test_security.c
        src/sha1.c
        src/telemetry.c
        src/accel_backend.c
        src/fpga_fb.c
        src/cue_parser.c
        src/cd_ripper.c
        src/disc_id.c
        src/chd_writer.c
        src/chd_extract.c
        src/tui.c
    )
    target_compile_definitions(test_security PRIVATE _FILE_OFFSET_BITS=64 _FORTIFY_SOURCE=2)
    target_compile_options(test_security PRIVATE -O2 -Wall -Wextra -Wformat -Wformat-security -fstack-protector-strong -fPIE)
    set_target_properties(test_security PROPERTIES LINK_FLAGS "-pie -Wl,-z,relro,-z,now")
    target_include_directories(test_security PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/deps/miniz-3.1.2"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flac/include"
    )
    target_link_libraries(test_security PRIVATE
        chdr-static
        zstd
        miniz
        FLAC
        m
        pthread
    )
endif()
