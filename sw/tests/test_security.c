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
#include "chd_writer.h"
#include "cue_parser.h"
#include "disc_id.h"
#include "fpga_fb.h"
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

	if (g_failures == 0) {
		printf("\nALL C SECURITY REGRESSION TESTS PASSED!\n");
		return 0;
	}
	fprintf(stderr, "\n%d SECURITY TEST(S) FAILED!\n", g_failures);
	return 1;
}
