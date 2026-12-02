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

When `cdfl` is enabled for `AUDIO` tracks (default and recommended for Redbook CD games like Sega CD, PC Engine CD, Saturn, PS1):
- **Why:** Lossless PCM audio compresses poorly with general LZ77/Zstd (~10–15% savings) but compresses **35–55%** with FLAC (`cdfl`).
- **Hardware Offload & Fallback:** On Cyclone V FPGA hardware (`v1.5+`, `CAPS_FLAC = 0x10`), audio hunks are offloaded to the dedicated RFC 9639 hardware FLAC encoder (`fpga/rtl/flac_enc.sv`, `CMD_FLAC_ENCODE` via `accel_flac_batch()`), which batches 1–4 audio hunks over DDR3 DMA, evaluates all 4 stereo decorrelation modes (Independent, Left/Side, Right/Side, Mid/Side) and CONSTANT + fixed predictors orders 0–4 with adaptive 8-partition Rice/Rice2 coding (0 DSPs), and falls back to VERBATIM if incompressible. In `--sw` mode (or when FPGA FLAC is unavailable), the host falls back seamlessly to dual-core ARM Cortex-A9 NEON `libFLAC` (`pw_run_arm_flac()`).
- **Exact `cdfl` Format:** Standard CHD `cdfl` encodes the big-endian 16-bit stereo PCM frames as raw FLAC frames (fixed blocksize = `cdfl_blocksize(hunkbytes)` = 2,352 stereo samples — 1 frame for 4-frame hunks, 2 frames for 8-frame hunks — without a `fLaC` STREAMINFO header, matching `libchdr_codec_cdfl.c`) with the raw-deflate subcode stream appended.
- **Pure Zstd Mode (`-c cdzs`):** If the user selects `Zstd (cdzs)` for audio tracks, audio hunks are sent to the 4 parallel FPGA Zstd lanes instead of `cdfl`—maximizing throughput at the expense of larger audio tracks.

---

## 5. SHA-1 Verification & Metadata (`CHT2`)

### Track Metadata (`CHT2` Tag = `0x43485432`)
For each track in the `.cue` sheet, CHD v5 writes a null-terminated ASCII metadata entry with tag `CHT2`:
```text
TRACK:1 TYPE:MODE1_RAW SUBTYPE:NONE FRAMES:123456 PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0
```
*(Exact formatting matches MAME `CDROM_TRACK_METADATA2_FORMAT`; `PAD:` is only present in GD-ROM `CHGD` metadata, while `CHT2` tracks implicitly pad to a 4-frame boundary.)*

### Dual SHA-1 Computation
1. **`rawsha1` (Hardware FPGA SHA-1):** Computed over the **exact logical uncompressed bytes** of the entire disc (`logicalbytes` = total frames × 2448, excluding trailing partial-hunk zero padding beyond `logicalbytes`).
2. **`sha1` (ARM Finalization):** Computed by feeding `rawsha1` (20 bytes) followed by all checksummed CHD metadata entries sorted by `(tag_be[4], SHA1(payload))` — hashing each entry's 4-byte big-endian tag + 20-byte payload SHA-1 — matching MAME `chd_file::compute_overall_sha1()` and `libchdr`.

---

## 6. Crash-Safe Batch Conversion & Deletion Protocol

When the user enables **"Delete originals on success"**, data safety is paramount—especially on SD cards or USB drives on MiSTer where power loss can happen:

1. **Pre-Flight Check:**
   - Parse `.cue`/`.iso` completely, reject symlinks (`lstat()` + `O_NOFOLLOW`), and verify every referenced `.bin`/`.iso` file is a readable regular file matching expected sector alignment and frame bounds (`<= CUE_MAX_TOTAL_FRAMES`).
   - Never overwrite an existing `.chd` unless `--overwrite` is explicitly enabled; skip already-converted discs by default (or, when `--delete-existing` is enabled, recompute the source disc's `rawsha1` and verify the existing `.chd` matches before removing originals).
2. **Temporary Output File:**
   - Create a uniquely named temp file `<disc_name>.chd.tmp.XXXXXXXX` (`O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC`) in the target directory.
3. **Flush & Full Read-Back Verification:**
   - Call `fsync()` on `<disc_name>.chd.tmp.XXXXXXXX`.
   - Re-open the temporary CHD using `chd_fast_verify_file()` (**`libchdr`** + dual-core NEON Zstd/ECC decoding + overlapped FPGA HW SHA-1/CRC-16).
   - Decompress every hunk, recompute the full disc `rawsha1`, and verify:
     - Header `rawsha1` and `sha1` match expected values.
     - Every hunk's CRC-16 matches the hunk map.
     - Recomputed `rawsha1` == header `rawsha1`.
4. **Atomic Commit:**
   - When `--overwrite` is off, commit via non-clobbering `link()`+`unlink()` on POSIX filesystems (falling back to `lstat()`+`rename()` on FAT/exFAT where hard links are unsupported), followed by parent directory `fsync()`. When `--overwrite` is on, atomically `rename()` + parent directory `fsync()`.
5. **Safe Deletion (Only if Steps 1–4 Succeed 100%):**
   - Delete **only** the exact `.cue`/`.iso` file and the exact `.bin` files explicitly referenced by `FILE "..."` directives inside that `.cue` (guarding against path traversal `..` or shared `.bin` files referenced by another `.cue` in the same folder!).
   - If *any* error or live cancellation occurs at any step, unlink `<disc_name>.chd.tmp.XXXXXXXX`, `fsync()` the parent directory, report the failure in the TUI/CLI summary, and **preserve all original `.bin`/`.cue`/`.iso` files untouched**.

---

## 7. Recursive Folder Discovery Rules

- Walk the selected directory recursively (depth-first, sorted alphabetically, capped at `CUE_MAX_SCAN_DEPTH = 32`, skipping symlinks).
- For **conversion**, match `*.cue` and `*.iso` (case-insensitive, since FAT32/exFAT on MiSTer is case-insensitive); for **extraction**, match `*.chd` (case-insensitive).
- Deduplicate referenced `.bin` tracks so multi-track Redbook dumps (`Game (Track 01).bin`, `Game (Track 02).bin`, ...) are treated as a single disc job.
- Conversion writes `<disc_name>.chd` alongside the original `.cue`/`.iso`, and extraction symmetrically writes `<disc_name>.cue`/`.bin`/`.iso` directly alongside the `.chd` file (optical ripping supports MiSTer drive priority, `--drive`, and `--dest` placement).

---

## 8. CHD Extraction Output Naming & Sanitization

When extracting `.chd` archives (`--extract`, TUI Extractor page, or Core OSD `P3`), outputs are placed directly in the same folder as the `.chd` file (`<chd_dir>/<sanitized_disc_name>.cue`/`.bin`/`.iso`):

- **Expected filename sanitization:** To stay compatible with MiSTer FAT32/exFAT filesystems and prevent hidden files or invalid `.cue` `FILE "..."` directives, `<disc_name>` is automatically sanitized:
  - Leading and trailing dots (`.`) are stripped (e.g., `.Hidden.chd` extracts as `Hidden.cue` + `Hidden.bin`).
  - Control characters (`< 0x20`), path separators (`/`, `\`), double quotes (`"`), and FAT/exFAT illegal characters (`:`, `*`, `?`, `<`, `>`, `|`) are replaced with `_`.
- **Overwrite safety:** When `--overwrite` is not set, extraction skips the disc if **either** the primary `.cue`/`.iso` file **or** any target `.bin` data file already exists, and uses atomic non-clobbering commits (`link()`+`unlink()` on POSIX filesystems, with `lstat()`+`rename()` fallback on FAT/exFAT).
