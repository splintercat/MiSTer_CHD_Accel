#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "accel_backend.h"
#include "cd_ripper.h"
#include "chd_extract.h"
#include "chd_writer.h"
#include "cue_parser.h"
#include "disc_id.h"
#include "fpga_fb.h"
#include "libchdr/cdrom.h"
#include "telemetry.h"

static int g_failures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
		g_failures++; \
	} \
} while (0)

#define REQUIRE(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [ABORT] requirement failed: %s (line %d)\n", #cond, __LINE__); \
		exit(2); \
	} \
} while (0)

static void write_file_bytes(const char *path, const void *data, size_t len) {
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(fd >= 0);
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, (const uint8_t *)data + off, len - off);
		REQUIRE(w > 0);
		off += (size_t)w;
	}
	close(fd);
}

static void make_bin_file(const char *path, uint32_t sectors, uint8_t seed) {
	uint8_t sec[2352];
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(fd >= 0);
	for (uint32_t s = 0; s < sectors; s++) {
		// Repeat every 8 sectors to exercise hunk deduplication too
		uint8_t v = (uint8_t)(seed + (s % 8U));
		for (size_t i = 0; i < sizeof(sec); i++) {
			sec[i] = (uint8_t)((v * 31U + i * 7U) & 0xFFU);
		}
		ssize_t w = write(fd, sec, sizeof(sec));
		REQUIRE(w == (ssize_t)sizeof(sec));
	}
	close(fd);
}

static void test_device_path_validation(void) {
	printf("[TEST] Optical device path validation & command injection defense...\n");
	cd_drive_t drv;
	char err[256];
	CHECK(cd_drive_open(&drv, "/dev/sr0'; touch /tmp/pwn #", err, sizeof(err)) != 0,
	      "cd_drive_open must reject shell metacharacter device");
	CHECK(cd_drive_open(&drv, "/etc/passwd", err, sizeof(err)) != 0,
	      "cd_drive_open must reject non-/dev path");
	CHECK(cd_drive_open(&drv, "/dev/../etc/passwd", err, sizeof(err)) != 0,
	      "cd_drive_open must reject .. traversal in device path");
	CHECK(cd_drive_eject("/dev/sr0'; echo PWNED #") != 0,
	      "cd_drive_eject must reject shell injection payload");
	CHECK(cd_drive_eject("/tmp/not_a_device") != 0,
	      "cd_drive_eject must reject non-/dev path");
}

static void test_disc_name_sanitization(void) {
	printf("[TEST] Ripper multi-disc path traversal sanitization...\n");
	const char *cases[] = {
		".. (Disc 1)",
		". (Disc 2)",
		"... (Disk 1)",
		"../../etc/passwd (Disc 1)",
		"....",
		".hidden (Disc 1)",
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		disc_identity_t id;
		memset(&id, 0, sizeof(id));
		snprintf(id.resolved_title, sizeof(id.resolved_title), "%s", cases[i]);
		disc_sanitize_names(&id);
		CHECK(strcmp(id.folder_name, ".") != 0 && strcmp(id.folder_name, "..") != 0,
		      "folder_name must never be . or ..");
		CHECK(strcmp(id.resolved_title, ".") != 0 && strcmp(id.resolved_title, "..") != 0,
		      "resolved_title must never be . or ..");
		CHECK(strchr(id.folder_name, '/') == NULL && strchr(id.folder_name, '\\') == NULL,
		      "folder_name must not contain path separators");
		CHECK(id.folder_name[0] != '.' && id.folder_name[0] != '\0',
		      "folder_name must not be empty or start with dot");
	}

	disc_identity_t valid;
	memset(&valid, 0, sizeof(valid));
	snprintf(valid.resolved_title, sizeof(valid.resolved_title), "Final Fantasy VII (USA) (Disc 1)");
	disc_sanitize_names(&valid);
	CHECK(strcmp(valid.folder_name, "Final Fantasy VII (USA)") == 0,
	      "valid multi-disc folder_name should still strip (Disc 1)");
}

static void test_cue_parser_security(const char *tmp) {
	printf("[TEST] CUE/ISO symlink, traversal, MSF overflow, and sparse size limits...\n");
	char p_secret[512], p_link[512], p_cue[512], p_iso[512];
	char err[256];
	cue_disc_t *disc = (cue_disc_t *)malloc(sizeof(*disc));
	REQUIRE(disc != NULL);

	// 1. Symlink BIN rejection
	snprintf(p_secret, sizeof(p_secret), "%s/secret_outside.bin", tmp);
	make_bin_file(p_secret, 4, 0x11);
	snprintf(p_link, sizeof(p_link), "%s/link.bin", tmp);
	REQUIRE(symlink(p_secret, p_link) == 0);
	snprintf(p_cue, sizeof(p_cue), "%s/symlink_test.cue", tmp);
	const char *sym_cue = "FILE \"link.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n";
	write_file_bytes(p_cue, sym_cue, strlen(sym_cue));
	CHECK(cue_parse(p_cue, disc, err, sizeof(err)) != 0,
	      "cue_parse must reject symlinked .bin files");

	// 2. Path traversal in FILE
	const char *trav_cue = "FILE \"../secret_outside.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n";
	write_file_bytes(p_cue, trav_cue, strlen(trav_cue));
	CHECK(cue_parse(p_cue, disc, err, sizeof(err)) != 0,
	      "cue_parse must reject .. in FILE directive");

	// 3. MSF overflow
	const char *msf_cue = "FILE \"secret_outside.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 9999999:00:00\n";
	write_file_bytes(p_cue, msf_cue, strlen(msf_cue));
	CHECK(cue_parse(p_cue, disc, err, sizeof(err)) != 0,
	      "cue_parse must reject overflowing MSF minutes");

	// 4. Huge sparse ISO (> CUE_MAX_TOTAL_FRAMES)
	snprintf(p_iso, sizeof(p_iso), "%s/huge_sparse.iso", tmp);
	int fd = open(p_iso, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(fd >= 0);
	REQUIRE(ftruncate(fd, (off_t)(CUE_MAX_TOTAL_FRAMES + 100U) * 2048LL) == 0);
	close(fd);
	CHECK(cue_parse(p_iso, disc, err, sizeof(err)) != 0,
	      "cue_parse must reject oversized sparse ISO");
	unlink(p_iso);

	// 5. Deep recursion scan_walk does not crash
	char deep[1024];
	snprintf(deep, sizeof(deep), "%s/deep", tmp);
	mkdir(deep, 0755);
	for (int i = 0; i < 42; i++) {
		size_t cur = strlen(deep);
		snprintf(deep + cur, sizeof(deep) - cur, "/d");
		mkdir(deep, 0755);
	}
	cue_list_t list;
	char deep_root[512];
	snprintf(deep_root, sizeof(deep_root), "%s/deep", tmp);
	CHECK(cue_scan_dir(deep_root, 1, &list) == 0,
	      "cue_scan_dir must handle deep directory trees without crashing");
	cue_list_free(&list);

	free(disc);
}

static void test_compression_and_io_safety(const char *tmp) {
	printf("[TEST] CHD compression, unique temp file symlink defense, and --delete-existing verification...\n");
	char dir_a[512], dir_b[512], bin_a[600], cue_a[600], bin_b[600], cue_b[600];
	snprintf(dir_a, sizeof(dir_a), "%s/disc_a", tmp);
	snprintf(dir_b, sizeof(dir_b), "%s/disc_b", tmp);
	mkdir(dir_a, 0755);
	mkdir(dir_b, 0755);

	snprintf(bin_a, sizeof(bin_a), "%s/game.bin", dir_a);
	snprintf(cue_a, sizeof(cue_a), "%s/game.cue", dir_a);
	make_bin_file(bin_a, 24, 0x33); // 16 data + 8 audio sectors
	const char *cue_txt =
		"FILE \"game.bin\" BINARY\n"
		"  TRACK 01 MODE1/2352\n"
		"    INDEX 01 00:00:00\n"
		"  TRACK 02 AUDIO\n"
		"    INDEX 01 00:00:16\n";
	write_file_bytes(cue_a, cue_txt, strlen(cue_txt));

	snprintf(bin_b, sizeof(bin_b), "%s/other.bin", dir_b);
	snprintf(cue_b, sizeof(cue_b), "%s/other.cue", dir_b);
	make_bin_file(bin_b, 24, 0x99); // Different content!
	const char *cue_b_txt =
		"FILE \"other.bin\" BINARY\n"
		"  TRACK 01 MODE1/2352\n"
		"    INDEX 01 00:00:00\n"
		"  TRACK 02 AUDIO\n"
		"    INDEX 01 00:00:16\n";
	write_file_bytes(cue_b, cue_b_txt, strlen(cue_b_txt));

	// Plant a symlink at legacy predictable temp path <dir_a>/game.chd.tmp -> sentinel.txt
	char sentinel[600], fake_tmp[600];
	snprintf(sentinel, sizeof(sentinel), "%s/sentinel.txt", tmp);
	snprintf(fake_tmp, sizeof(fake_tmp), "%s/game.chd.tmp", dir_a);
	const char *magic = "DO_NOT_OVERWRITE_SENTINEL";
	write_file_bytes(sentinel, magic, strlen(magic));
	REQUIRE(symlink(sentinel, fake_tmp) == 0);

	accel_backend_t accel;
	REQUIRE(accel_init_ex(&accel, 3, 1) == 0);

	cue_disc_t *da = (cue_disc_t *)malloc(sizeof(*da));
	cue_disc_t *db = (cue_disc_t *)malloc(sizeof(*db));
	REQUIRE(da && db);
	char err[256] = {0};
	CHECK(cue_parse(cue_a, da, err, sizeof(err)) == 0, "parse valid disc A");
	CHECK(cue_parse(cue_b, db, err, sizeof(err)) == 0, "parse valid disc B");

	chd_convert_opts_t opts;
	memset(&opts, 0, sizeof(opts));
	opts.audio_codec     = AUDIO_CODEC_FLAC;
	opts.frames_per_hunk = 8;
	opts.zstd_level      = 3;
	opts.verify_after    = 1;

	chd_telemetry_t telem;
	char out_a[CUE_PATH_MAX], out_b[CUE_PATH_MAX];
	CHECK(chd_convert_disc(da, &opts, &accel, &telem, NULL, NULL, out_a, sizeof(out_a), err, sizeof(err)) == CONVERT_OK,
	      "convert disc A with FLAC+Zstd and full verification");

	// Verify sentinel was untouched by temp file creation
	char sbuf[64] = {0};
	int sfd = open(sentinel, O_RDONLY);
	REQUIRE(sfd >= 0);
	ssize_t sr = read(sfd, sbuf, sizeof(sbuf) - 1);
	close(sfd);
	CHECK(sr == (ssize_t)strlen(magic) && strcmp(sbuf, magic) == 0,
	      "legacy game.chd.tmp symlink target must remain untouched");

	// Convert disc B (different content) with 4-frame hunks & Zstd audio
	opts.audio_codec     = AUDIO_CODEC_ZSTD;
	opts.frames_per_hunk = 4;
	CHECK(chd_convert_disc(db, &opts, &accel, &telem, NULL, NULL, out_b, sizeof(out_b), err, sizeof(err)) == CONVERT_OK,
	      "convert disc B with 4-frame Zstd and full verification");

	// Test --delete-existing when existing CHD is valid BUT belongs to a DIFFERENT disc (B placed at A's path)!
	char saved_a_chd[600];
	snprintf(saved_a_chd, sizeof(saved_a_chd), "%s/saved_a.chd", tmp);
	REQUIRE(rename(out_a, saved_a_chd) == 0);
	REQUIRE(rename(out_b, out_a) == 0); // Swap B's valid CHD into A's output path

	opts.delete_if_chd_exists = 1;
	opts.overwrite = 0;
	chd_convert_result_t r_mismatch = chd_convert_disc(
		da, &opts, &accel, &telem, NULL, NULL, out_a, sizeof(out_a), err, sizeof(err));
	CHECK(r_mismatch == CONVERT_ERROR,
	      "--delete-existing must reject valid CHD whose rawsha1 does not match source disc");
	struct stat st;
	CHECK(stat(cue_a, &st) == 0 && stat(bin_a, &st) == 0,
	      "originals must be preserved when existing CHD does not match source");

	// Now restore A's genuine CHD and verify --delete-existing succeeds & deletes originals
	REQUIRE(rename(saved_a_chd, out_a) == 0);
	chd_convert_result_t r_match = chd_convert_disc(
		da, &opts, &accel, &telem, NULL, NULL, out_a, sizeof(out_a), err, sizeof(err));
	CHECK(r_match == CONVERT_SKIPPED_DELETED,
	      "--delete-existing must succeed when existing CHD matches source rawsha1");
	CHECK(stat(cue_a, &st) != 0 && stat(bin_a, &st) != 0,
	      "originals should be deleted after verified match");

	free(da);
	free(db);
	accel_free(&accel);
}

typedef struct {
	int calls;
	int cancel_at;
} test_cancel_state_t;

static int test_cancel_after_n(void *userdata) {
	test_cancel_state_t *st = (test_cancel_state_t *)userdata;
	st->calls++;
	return (st->calls >= st->cancel_at) ? 1 : 0;
}

static int count_tmp_chd_files(const char *dir_path) {
	DIR *d = opendir(dir_path);
	if (!d) return -1;
	int cnt = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strstr(ent->d_name, ".chd.tmp.") != NULL) cnt++;
	}
	closedir(d);
	return cnt;
}

static void test_cancel_and_tmp_cleanup(const char *tmp) {
	printf("[TEST] Mid-conversion & mid-verification cancel cleans up .chd.tmp.* and preserves originals...\n");

	char subdir[512];
	snprintf(subdir, sizeof(subdir), "%s/cancel_dir", tmp);
	REQUIRE(mkdir(subdir, 0755) == 0);

	char bin_p[600], cue_p[600], chd_p[600], err[256] = {0};
	snprintf(bin_p, sizeof(bin_p), "%s/cancel_game.bin", subdir);
	snprintf(cue_p, sizeof(cue_p), "%s/cancel_game.cue", subdir);
	snprintf(chd_p, sizeof(chd_p), "%s/cancel_game.chd", subdir);

	// 64 sectors (8 hunks = 2 full 4-hunk batches) so cancel hits mid-conversion & mid-verify
	FILE *bf = fopen(bin_p, "wb");
	REQUIRE(bf != NULL);
	uint8_t sec[2352];
	for (int s = 0; s < 64; s++) {
		for (int i = 0; i < 2352; i++) sec[i] = (uint8_t)((s * 29 + i * 7) & 0xFF);
		REQUIRE(fwrite(sec, 1, sizeof(sec), bf) == sizeof(sec));
	}
	fclose(bf);
	const char *ccue = "FILE \"cancel_game.bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n";
	write_file_bytes(cue_p, ccue, strlen(ccue));

	cue_disc_t *d = (cue_disc_t *)calloc(1, sizeof(cue_disc_t));
	REQUIRE(d != NULL);
	REQUIRE(cue_parse(cue_p, d, err, sizeof(err)) == 0);

	accel_backend_t accel;
	REQUIRE(accel_init_ex(&accel, 3, 1) == 0);

	chd_convert_opts_t opts;
	memset(&opts, 0, sizeof(opts));
	opts.audio_codec      = AUDIO_CODEC_FLAC;
	opts.frames_per_hunk  = 8;
	opts.zstd_level       = 3;
	opts.verify_after     = 1;
	opts.delete_originals = 1; // Originals MUST stay intact when cancelled!

	// 1) Cancel mid-conversion (on 2nd batch)
	test_cancel_state_t cs1 = { 0, 2 };
	opts.cancel_cb       = test_cancel_after_n;
	opts.cancel_userdata = &cs1;
	chd_telemetry_t telem;
	char out_p[CUE_PATH_MAX];
	chd_convert_result_t r1 = chd_convert_disc(d, &opts, &accel, &telem, NULL, NULL,
	                                           out_p, sizeof(out_p), err, sizeof(err));
	struct stat st;
	CHECK(r1 == CONVERT_CANCELLED, "mid-conversion cancel must return CONVERT_CANCELLED");
	CHECK(count_tmp_chd_files(subdir) == 0, "mid-conversion cancel must unlink all .chd.tmp.* files");
	CHECK(stat(chd_p, &st) != 0, "mid-conversion cancel must not create final .chd");
	CHECK(stat(bin_p, &st) == 0 && stat(cue_p, &st) == 0, "mid-conversion cancel must preserve originals");

	// 2) Cancel during verification (after the 2 conversion batches + pre-verify check)
	test_cancel_state_t cs2 = { 0, 4 };
	opts.cancel_cb       = test_cancel_after_n;
	opts.cancel_userdata = &cs2;
	chd_convert_result_t r2 = chd_convert_disc(d, &opts, &accel, &telem, NULL, NULL,
	                                           out_p, sizeof(out_p), err, sizeof(err));
	CHECK(r2 == CONVERT_CANCELLED, "mid-verification cancel must return CONVERT_CANCELLED");
	CHECK(count_tmp_chd_files(subdir) == 0, "mid-verification cancel must unlink all .chd.tmp.* files");
	CHECK(stat(chd_p, &st) != 0, "mid-verification cancel must not commit unverified .chd");
	CHECK(stat(bin_p, &st) == 0 && stat(cue_p, &st) == 0, "mid-verification cancel must preserve originals");

	free(d);
	accel_free(&accel);
}

static void test_ansi_parser_safety(void) {
	printf("[TEST] FPGA framebuffer ANSI parser huge numeric CSI safety...\n");
	fpga_fb_t fb;
	fpga_fb_write_ansi(&fb, "\033[999999999999999999999999999999999mHello");
	CHECK((fb.cells[2][4] & 0x7FU) == 'H', "ANSI parser should handle huge CSI numbers safely");
}

static uint8_t *read_entire_file(const char *path, size_t *len_out) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz < 0) { fclose(f); return NULL; }
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1U);
	if (!buf) { fclose(f); return NULL; }
	size_t n = (sz > 0) ? fread(buf, 1, (size_t)sz, f) : 0;
	fclose(f);
	if (n != (size_t)sz) { free(buf); return NULL; }
	*len_out = (size_t)sz;
	return buf;
}

static void test_ecc_generate_fast_exact(void) {
	printf("[TEST] Fast NEON/SWAR ECC generator bit-exactness vs libchdr (Mode 1 & Mode 2)...\n");
	static const uint8_t sync12[12] = { 0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00 };
	uint32_t rng = 0xCAFE1234U;
	for (int mode = 1; mode <= 2; mode++) {
		for (int iter = 0; iter < 32; iter++) {
			uint8_t sec_fast[2352], sec_ref[2352];
			memcpy(sec_fast, sync12, 12);
			sec_fast[12] = 0x00;
			sec_fast[13] = 0x02;
			sec_fast[14] = (uint8_t)iter;
			sec_fast[15] = (uint8_t)mode;
			for (int i = 16; i < 2076; i++) {
				rng = rng * 1664525U + 1013904223U;
				sec_fast[i] = (uint8_t)(rng >> 24);
			}
			memset(sec_fast + 2076, 0xAA, 276);
			memcpy(sec_ref, sec_fast, 2352);

			chd_ecc_generate_fast(sec_fast);
			ecc_generate(sec_ref);

			CHECK(memcmp(sec_fast, sec_ref, 2352) == 0,
			      "chd_ecc_generate_fast must match libchdr ecc_generate byte-for-byte");
			CHECK(ecc_verify(sec_fast) != 0,
			      "chd_ecc_generate_fast output must pass libchdr ecc_verify");
		}
	}
}

static int count_any_tmp_files(const char *dir_path) {
	DIR *d = opendir(dir_path);
	if (!d) return 0;
	int cnt = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strstr(ent->d_name, ".tmp.") != NULL) cnt++;
	}
	closedir(d);
	return cnt;
}

static void test_chd_extract_roundtrip_and_safety(const char *tmp) {
	printf("[TEST] CHD extraction round-trip (BIN+CUE single/split, ISO, auto-fallback, cancel, --delete-chd)...\n");
	static const uint8_t sync12[12] = { 0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00 };

	char dir_mix[512], dir_iso[512];
	snprintf(dir_mix, sizeof(dir_mix), "%s/ext_mix", tmp);
	snprintf(dir_iso, sizeof(dir_iso), "%s/ext_iso", tmp);
	REQUIRE(mkdir(dir_mix, 0755) == 0);
	REQUIRE(mkdir(dir_iso, 0755) == 0);

	// 1. Build mixed Mode 2/2352 (18 frames w/ real ECC -> tests 4-frame CHD padding!)
	//    + Audio Track 2 (12 frames w/ 4-frame INDEX 00->01 pregap) + Audio Track 3 (10 frames)
	const uint32_t t1_f = 18, t2_f = 12, t3_f = 10;
	const uint32_t tot_f = t1_f + t2_f + t3_f;
	uint8_t *orig_mix = (uint8_t *)malloc((size_t)tot_f * 2352U);
	REQUIRE(orig_mix != NULL);
	uint32_t rng = 0x13572468U;
	for (uint32_t s = 0; s < tot_f; s++) {
		uint8_t *sec = orig_mix + (size_t)s * 2352U;
		if (s < t1_f) {
			memcpy(sec, sync12, 12);
			sec[12] = 0x00; sec[13] = 0x02; sec[14] = (uint8_t)s; sec[15] = 0x02; // Mode 2!
			for (int i = 16; i < 2076; i++) {
				rng = rng * 1664525U + 1013904223U;
				sec[i] = (uint8_t)(rng >> 24);
			}
			chd_ecc_generate_fast(sec); // real Mode 2 ECC so CHD scrubs & regenerates it!
		} else {
			for (int i = 0; i < 2352; i++) {
				sec[i] = (uint8_t)(((s * 53U) + (uint32_t)(i * 3)) & 0xFFU);
			}
		}
	}

	char mix_bin[600], mix_cue[600], mix_chd[CUE_PATH_MAX], err[256] = {0};
	snprintf(mix_bin, sizeof(mix_bin), "%s/mix_disc.bin", dir_mix);
	snprintf(mix_cue, sizeof(mix_cue), "%s/mix_disc.cue", dir_mix);
	write_file_bytes(mix_bin, orig_mix, (size_t)tot_f * 2352U);
	const char *mcue_txt =
		"FILE \"mix_disc.bin\" BINARY\n"
		"  TRACK 01 MODE2/2352\n"
		"    INDEX 01 00:00:00\n"
		"  TRACK 02 AUDIO\n"
		"    INDEX 00 00:00:18\n"
		"    INDEX 01 00:00:22\n"
		"  TRACK 03 AUDIO\n"
		"    INDEX 01 00:00:30\n";
	write_file_bytes(mix_cue, mcue_txt, strlen(mcue_txt));

	accel_backend_t accel;
	REQUIRE(accel_init_ex(&accel, 6, 1) == 0);

	cue_disc_t *disc = (cue_disc_t *)calloc(1, sizeof(*disc));
	REQUIRE(disc != NULL);
	REQUIRE(cue_parse(mix_cue, disc, err, sizeof(err)) == 0);

	chd_convert_opts_t copts;
	memset(&copts, 0, sizeof(copts));
	copts.audio_codec     = AUDIO_CODEC_FLAC;
	copts.frames_per_hunk = 8;
	copts.high_comp       = 1;
	copts.zstd_level      = 6;
	copts.verify_after    = 1;

	chd_telemetry_t telem;
	CHECK(chd_convert_disc(disc, &copts, &accel, &telem, NULL, NULL,
	                       mix_chd, sizeof(mix_chd), err, sizeof(err)) == CONVERT_OK,
	      "convert mixed Mode2+ECC+FLAC disc to CHD");

	// Extract 1a: Single BIN+CUE
	chd_extract_opts_t eopts;
	memset(&eopts, 0, sizeof(eopts));
	eopts.format    = EXTRACT_FMT_CUE_SINGLE;
	eopts.overwrite = 0;
	char out_pri[CUE_PATH_MAX] = {0};
	chd_extract_fmt_t act_fmt = EXTRACT_FMT_ISO;
	CHECK(chd_extract_disc(mix_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_OK,
	      "extract mixed CHD to single BIN+CUE");
	CHECK(act_fmt == EXTRACT_FMT_CUE_SINGLE, "single BIN+CUE format preserved");

	char ext_bin_p[640];
	snprintf(ext_bin_p, sizeof(ext_bin_p), "%s/mix_disc/mix_disc.bin", dir_mix);
	size_t ext_len = 0;
	uint8_t *ext_buf = read_entire_file(ext_bin_p, &ext_len);
	CHECK(ext_buf != NULL && ext_len == (size_t)tot_f * 2352U &&
	      memcmp(ext_buf, orig_mix, ext_len) == 0,
	      "extracted single .bin must be byte-for-byte identical to original .bin");
	free(ext_buf);

	// Skip when overwrite == 0
	CHECK(chd_extract_disc(mix_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_SKIPPED_EXISTS,
	      "extract must skip existing output when overwrite=0");

	// Extract 1b: Split per-track BIN+CUE (Redump style)
	eopts.format    = EXTRACT_FMT_CUE_SPLIT;
	eopts.overwrite = 1;
	CHECK(chd_extract_disc(mix_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_OK,
	      "extract mixed CHD to split per-track BIN+CUE");
	const uint32_t tf[3] = { t1_f, t2_f, t3_f };
	size_t off = 0;
	for (int t = 0; t < 3; t++) {
		char tp[640];
		snprintf(tp, sizeof(tp), "%s/mix_disc/mix_disc (Track %02d).bin", dir_mix, t + 1);
		size_t tl = 0;
		uint8_t *tb = read_entire_file(tp, &tl);
		CHECK(tb != NULL && tl == (size_t)tf[t] * 2352U &&
		      memcmp(tb, orig_mix + off, tl) == 0,
		      "split track .bin must match original track bytes exactly");
		free(tb);
		off += (size_t)tf[t] * 2352U;
	}

	// Extract 1c: Request ISO on multi-track disc -> must auto-fallback to BIN+CUE!
	eopts.format    = EXTRACT_FMT_ISO;
	eopts.overwrite = 1;
	CHECK(chd_extract_disc(mix_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_OK,
	      "ISO extract on multi-track disc must succeed via auto-fallback");
	CHECK(act_fmt == EXTRACT_FMT_CUE_SINGLE,
	      "ISO extract on multi-track/audio disc must auto-fallback to BIN+CUE");

	// 2. Single Data-Track Mode 1/2352 (with real ECC) -> CHD -> 2048B ISO!
	const uint32_t iso_f = 40; // 5 hunks -> 2 batches for mid-extract cancel too
	uint8_t *orig_m1 = (uint8_t *)malloc((size_t)iso_f * 2352U);
	REQUIRE(orig_m1 != NULL);
	for (uint32_t s = 0; s < iso_f; s++) {
		uint8_t *sec = orig_m1 + (size_t)s * 2352U;
		memcpy(sec, sync12, 12);
		sec[12] = 0x00; sec[13] = 0x02; sec[14] = (uint8_t)s; sec[15] = 0x01; // Mode 1
		for (int i = 16; i < 2064; i++) {
			rng = rng * 1664525U + 1013904223U;
			sec[i] = (uint8_t)(rng >> 24);
		}
		memset(sec + 2064, 0, 12); // EDC/reserved
		chd_ecc_generate_fast(sec);
	}
	char iso_bin[600], iso_cue[600], iso_chd[CUE_PATH_MAX];
	snprintf(iso_bin, sizeof(iso_bin), "%s/data_only.bin", dir_iso);
	snprintf(iso_cue, sizeof(iso_cue), "%s/data_only.cue", dir_iso);
	write_file_bytes(iso_bin, orig_m1, (size_t)iso_f * 2352U);
	const char *icue_txt = "FILE \"data_only.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n";
	write_file_bytes(iso_cue, icue_txt, strlen(icue_txt));

	REQUIRE(cue_parse(iso_cue, disc, err, sizeof(err)) == 0);
	CHECK(chd_convert_disc(disc, &copts, &accel, &telem, NULL, NULL,
	                       iso_chd, sizeof(iso_chd), err, sizeof(err)) == CONVERT_OK,
	      "convert single-track Mode1/2352 disc to CHD");

	// 2a. Symlink CHD rejection
	char sym_chd[600];
	snprintf(sym_chd, sizeof(sym_chd), "%s/link_disc.chd", dir_iso);
	REQUIRE(symlink(iso_chd, sym_chd) == 0);
	eopts.format = EXTRACT_FMT_ISO;
	eopts.overwrite = 1;
	eopts.delete_chd = 0;
	CHECK(chd_extract_disc(sym_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_ERROR,
	      "chd_extract_disc must reject symlinked .chd");

	// 2b. Mid-extraction cancel: removes .tmp.* + empty folder + keeps source .chd even with delete_chd=1!
	test_cancel_state_t ecs = { 0, 1 };
	eopts.format          = EXTRACT_FMT_ISO;
	eopts.overwrite       = 1;
	eopts.delete_chd      = 1;
	eopts.cancel_cb       = test_cancel_after_n;
	eopts.cancel_userdata = &ecs;
	struct stat st;
	char iso_out_dir[640];
	snprintf(iso_out_dir, sizeof(iso_out_dir), "%s/data_only", dir_iso);
	CHECK(chd_extract_disc(iso_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_CANCELLED,
	      "mid-extraction cancel must return EXTRACT_CANCELLED");
	CHECK(stat(iso_out_dir, &st) != 0,
	      "mid-extraction cancel must remove newly created empty output folder");
	CHECK(count_any_tmp_files(dir_iso) == 0,
	      "mid-extraction cancel must leave zero .tmp.* files");
	CHECK(stat(iso_chd, &st) == 0,
	      "mid-extraction cancel must preserve source .chd even if delete_chd=1");

	// 2c. Corrupt CHD with delete_chd=1 -> MUST fail and preserve source .chd!
	char bad_chd[640];
	snprintf(bad_chd, sizeof(bad_chd), "%s/corrupt_disc.chd", dir_iso);
	size_t chd_sz = 0;
	uint8_t *chd_bytes = read_entire_file(iso_chd, &chd_sz);
	REQUIRE(chd_bytes != NULL && chd_sz > 256);
	chd_bytes[chd_sz / 2] ^= 0xFFU; // corrupt payload byte
	write_file_bytes(bad_chd, chd_bytes, chd_sz);
	free(chd_bytes);

	eopts.cancel_cb = NULL;
	eopts.delete_chd = 1;
	CHECK(chd_extract_disc(bad_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_ERROR,
	      "corrupt CHD extraction must fail");
	CHECK(stat(bad_chd, &st) == 0,
	      "corrupt CHD must NOT be deleted when extraction fails");

	// 2d. Valid ISO extraction with delete_chd=1 -> byte-exact 2048B ISO & deletes source .chd!
	eopts.format     = EXTRACT_FMT_ISO;
	eopts.overwrite  = 1;
	eopts.delete_chd = 1;
	CHECK(chd_extract_disc(iso_chd, &eopts, &accel, &telem, NULL, NULL,
	                       out_pri, sizeof(out_pri), &act_fmt, err, sizeof(err)) == EXTRACT_OK,
	      "extract single-track Mode1 CHD to 2048B ISO with --delete-chd");
	CHECK(act_fmt == EXTRACT_FMT_ISO, "single data track must output ISO");
	CHECK(stat(iso_chd, &st) != 0,
	      "verified extraction with --delete-chd must delete source .chd");

	size_t ext_iso_len = 0;
	uint8_t *ext_iso = read_entire_file(out_pri, &ext_iso_len);
	int iso_ok = (ext_iso != NULL && ext_iso_len == (size_t)iso_f * 2048U);
	for (uint32_t s = 0; iso_ok && s < iso_f; s++) {
		if (memcmp(ext_iso + (size_t)s * 2048U, orig_m1 + (size_t)s * 2352U + 16U, 2048U) != 0) {
			iso_ok = 0;
		}
	}
	CHECK(iso_ok, "extracted 2048B ISO sectors must match Mode1 user data byte-for-byte");
	free(ext_iso);

	// 2e. Verify chd_scan_dir skips symlinks & finds regular .chd files
	cue_list_t clist;
	CHECK(chd_scan_dir(dir_mix, 1, &clist) == 0 && clist.count == 1,
	      "chd_scan_dir must find regular .chd file");
	cue_list_free(&clist);

	free(orig_mix);
	free(orig_m1);
	free(disc);
	accel_free(&accel);
}

int main(void) {
	char tmpl[] = "/tmp/mister_chd_sec_XXXXXX";
	char *tmp = mkdtemp(tmpl);
	REQUIRE(tmp != NULL);

	test_device_path_validation();
	test_disc_name_sanitization();
	test_cue_parser_security(tmp);
	test_compression_and_io_safety(tmp);
	test_cancel_and_tmp_cleanup(tmp);
	test_ansi_parser_safety();
	test_ecc_generate_fast_exact();
	test_chd_extract_roundtrip_and_safety(tmp);

	if (g_failures == 0) {
		printf("\nALL C SECURITY REGRESSION TESTS PASSED!\n");
		return 0;
	}
	fprintf(stderr, "\n%d SECURITY TEST(S) FAILED!\n", g_failures);
	return 1;
}
