# CHD v5 Specification & `createcd` Conversion Pipeline

This document specifies how `mister-chd-accel` produces **bit-exact, 100% compatible CHD v5 files** equivalent to `chdman createcd` that pass `chdman verify` and load cleanly in MiSTer (`libchdr`) and software emulators (RetroArch, MAME, Mednafen, etc.).

---

## 1. CHD v5 File Layout

A CHD v5 file consists of four regions (all multi-byte integers are **Big-Endian**):

```text
+--------------------------------------------------+  Offset 0x00
| CHD v5 Header (124 bytes)                        |
|   tag = "MComprHD", length = 124, version = 5    |
|   compressors[0..3] (4 x 4-byte FourCC tags)     |
|   logicalbytes, mapoffset, metaoffset            |
|   hunkbytes, unitbytes (2448 for CD)             |
|   rawsha1[20], sha1[20], parentsha1[20]          |
+--------------------------------------------------+
| Compressed Hunk Data Payloads                    |  Written sequentially
|   (Hunk 0, Hunk 1, ..., Hunk N-1)                |  (or self/uncompressed)
+--------------------------------------------------+  metaoffset
| Metadata Chain                                   |
|   CHT2 entries (1 per CD track, sorted/linked)   |
+--------------------------------------------------+  mapoffset
| Compressed Hunk Map                              |
|   (RLE + Huffman encoded table of hunk offsets,  |
|    lengths, codec index, and CRC16)              |
+--------------------------------------------------+  EOF
```

### Codec Table (`compressors[0..3]`)

Depending on the user's audio codec option in the TUI:

| Mode | `compressors[0]` | `compressors[1]` | `compressors[2]` | `compressors[3]` | Equivalent `chdman` Flag |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **Default (Hybrid)** | `cdzs` | `cdfl` | `0` (unused) | `0` (unused) | `-c cdzs,cdfl` |
| **Pure Zstd** | `cdzs` | `0` (unused) | `0` (unused) | `0` (unused) | `-c cdzs` |

> **Note:** CHD v5 also supports built-in pseudo-codecs per hunk without declaring them in `compressors[]`:
> - `COMPRESSION_NONE` (uncompressed fallback if compression expands the hunk)
> - `COMPRESSION_SELF` (deduplication pointing to an earlier identical hunk — very common for zero-padded pregap/postgap hunks!)

---

## 2. CD-ROM Sector & Hunk Geometry

### Frame Structure (`unitbytes = 2448`)
Each CD-ROM frame (sector) in CHD is **2,448 bytes**:
- **Bytes `0..2351` (2,352 bytes):** Raw sector data (Mode 1, Mode 2/XA, or 16-bit stereo Redbook PCM audio).
  - If the input `.bin` uses 2048-byte Mode 1 sectors (e.g., `MODE1/2048` in `.cue`), the ARM reader expands each sector to 2352 bytes by prepending the 12-byte sync pattern + 4-byte MSF header and regenerating EDC/ECC (matching `chdman` behavior).
  - For `AUDIO` tracks, CD-DA PCM samples in `.bin` are little-endian, whereas CHD stores audio frames **big-endian** (16-bit byte-swapped) inside the logical stream—matching `chdman createcd`!
- **Bytes `2352..2447` (96 bytes):** Subchannel data (R–W / P–W). Standard `.bin`/`.cue` files do not contain subchannel data, so these 96 bytes are zero-filled per frame.

### Hunk Sizing (`hunkbytes`)
- **Standard `chdman` default:** `8 frames/hunk` → `8 × 2448 = 19,584 bytes` (`18,816 B` main + `768 B` subcode).
- **MiSTer fast-seek option:** `4 frames/hunk` → `4 × 2448 = 9,792 bytes` (`9,408 B` main + `384 B` subcode). Slightly larger files (~1–2%) with faster random seeks on MiSTer cores.
- Tracks are padded to a 4-frame boundary (`CD_TRACK_PADDING = 4`) between tracks in CHD `CHT2` metadata, exactly as `chdman createcd` does.

---

## 3. Exact `cdzs` Codec Hunk Binary Format

Per MAME's `chd_cd_compressor<chd_zstd_compressor, chd_zstd_compressor>` (`src/lib/util/chdcodec.cpp`) and `libchdr` (`src/libchdr_codec_cdzs.c`):

When compressing a CD hunk of $F$ frames ($F = 4$ or $8$, total $F \times 2448$ bytes):

1. **De-interleave & ECC Scrub (Per Frame $i \in [0, F-1]$):**
   - Split the hunk into two contiguous buffers:
     - `base_buf` ($F \times 2352$ bytes): Main sector data.
     - `subcode_buf` ($F \times 96$ bytes): Subchannel data.
   - **ECC/Sync Scrubbing (`ecc_verify`):** For each 2352-byte data frame, check if the 12-byte CD sync header (`00 FF FF FF FF FF FF FF FF FF FF 00`) and Mode 1 / Mode 2 Form 1 ECC P/Q parity bytes are valid.
     - If valid, set bit $i$ in the `ecc_bitmap` byte array ($\lceil F/8 \rceil$ bytes = 1 byte for $F \le 8$) and **zero out** the 12-byte sync header + 276-byte ECC parity bytes in `base_buf`! (The decompressor deterministically regenerates them, dramatically improving compression!)
2. **Compress `base_buf` with Zstandard (FPGA Hardware Engine / ARM Zstd):**
   - Produces a valid RFC 8878 Zstd frame of length `complen_base` bytes.
3. **Compress `subcode_buf` with Zstandard (`cdzs`) — vs. raw Deflate (`cdfl`):**
   - For `cdzs`, `subcode_buf` is compressed with **Zstandard** into a Zstd frame of length `complen_sub` bytes. (When all 96-byte subcodes are zeros—true for 99.9% of `.bin`/`.cue` dumps—this compresses to a small constant RLE Zstd frame that is cached!)
   - For `cdfl`, `subcode_buf` is compressed with **raw Deflate** (no zlib header).
4. **Assemble Final `cdzs` Hunk Output:**
   ```text
   +----------------------------------------------------+
   | ecc_bitmap         : (F + 7) / 8 bytes (1 byte)    |
   | complen_base       : 2 bytes BE (if hunk < 64 KB)  |  (3 bytes BE if hunk >= 64 KB)
   | base_zstd_payload  : complen_base bytes            |
   | subcode_zstd_data  : complen_sub bytes             |
   +----------------------------------------------------+
   ```
5. **Incompressible Fallback:** If `total_cdzs_len >= hunkbytes`, discard the compressed output and store the raw hunk with `COMPRESSION_NONE`.

---

## 4. Audio Codec Option: `cdfl` (FLAC) vs `cdzs` (Zstd)

When `cdfl` is enabled for `AUDIO` tracks (recommended for Redbook CD games like Sega CD, PC Engine CD, Saturn, PS1):
- **Why:** Lossless PCM audio compresses poorly with general LZ77/Zstd (~10–15% savings) but compresses **35–55%** with FLAC (`cdfl`).
- **Concurrency:** While the FPGA's parallel Zstd lanes compress data tracks (or while I/O buffers next tracks), both ARM Cortex-A9 cores run `libFLAC` (`cdfl` codec) with NEON optimizations on audio hunks.
- **Exact `cdfl` Format:** Standard CHD `cdfl` compresses the big-endian PCM frames with `libFLAC` (fixed blocksize = `cdfl_blocksize(hunkbytes)`, endian-swapped per CHD spec) + raw zlib subcode stream appended.
- **Pure Zstd Mode (`-c cdzs`):** If the user selects "Pure Zstd (FPGA All)" in the TUI, audio hunks are simply sent to the FPGA Zstd lanes instead of `libFLAC`—maximizing speed at the expense of larger audio tracks.

---

## 5. SHA-1 Verification & Metadata (`CHT2`)

### Track Metadata (`CHT2` Tag = `0x43485432`)
For each track in the `.cue` sheet, CHD v5 writes a null-terminated ASCII metadata entry with tag `CHT2`:
```text
TRACK:1 TYPE:MODE1_RAW SUBTYPE:NONE FRAMES:123456 PAD:0 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0
```
*(Exact formatting must match MAME `CDROM_TRACK_METADATA2_FORMAT`.)*

### Dual SHA-1 Computation
1. **`rawsha1` (Hardware FPGA SHA-1):** Computed over the **exact logical uncompressed bytes** of the entire disc (`logicalbytes` = total frames × 2448, excluding trailing partial-hunk zero padding beyond `logicalbytes`).
2. **`sha1` (ARM Finalization):** Computed by feeding `rawsha1` (20 bytes) followed by all checksummed CHD metadata entries sorted by `(tag_be[4], SHA1(payload))` — hashing each entry's 4-byte big-endian tag + 20-byte payload SHA-1 — matching MAME `chd_file::compute_overall_sha1()` and `libchdr`.

---

## 6. Crash-Safe Batch Conversion & Deletion Protocol

When the user enables **"Delete originals on success"**, data safety is paramount—especially on SD cards or USB drives on MiSTer where power loss can happen:

1. **Pre-Flight Check:**
   - Parse `.cue` completely and verify every referenced `.bin` file exists, is readable, and matches expected sector alignment.
   - Check destination filesystem free space (require at least `1.05 × source_size` or a safe margin before starting).
   - Never overwrite an existing `.chd` unless the user explicitly enables overwrite mode; skip already-converted discs by default.
2. **Temporary Output File:**
   - Write to `<disc_name>.chd.tmp` in the target directory.
3. **Flush & Full Read-Back Verification:**
   - Call `fsync()` on `<disc_name>.chd.tmp`.
   - Re-open `<disc_name>.chd.tmp` using **`libchdr`** (the exact library MiSTer cores use to play games!).
   - Decompress every hunk, recompute the full disc `rawsha1` and `sha1`, and verify:
     - Every hunk's CRC16 matches the hunk map.
     - Recomputed `rawsha1` == header `rawsha1`.
     - Recomputed `sha1` == header `sha1`.
4. **Atomic Commit:**
   - `rename("<disc_name>.chd.tmp", "<disc_name>.chd")` + `fsync()` parent directory.
5. **Safe Deletion (Only if Steps 1–4 Succeed 100%):**
   - Delete **only** the exact `.cue` file and the exact `.bin` files explicitly referenced by `FILE "..."` directives inside that `.cue` (guarding against path traversal `..` or shared files referenced by another `.cue` in the same folder!).
   - If *any* error occurs at any step, remove `<disc_name>.chd.tmp`, log the failure in the TUI summary + `/media/fat/Scripts/.chd_accel/last_run.log`, and **preserve all original `.bin`/`.cue` files untouched**.

---

## 7. Recursive Folder Discovery Rules

- Walk the selected directory recursively (depth-first, sorted alphabetically).
- Match `*.cue` / `*.CUE` (case-insensitive, since FAT32/exFAT on MiSTer is case-insensitive).
- Deduplicate referenced `.bin` tracks so multi-track Redbook dumps (`Game (Track 01).bin`, `Game (Track 02).bin`, ...) are treated as a single disc job.
- Output `<cue_basename>.chd` alongside the original `.cue` (or into an optional mirrored output directory).
