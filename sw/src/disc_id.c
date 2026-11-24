#define _GNU_SOURCE
#include "disc_id.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

static uint32_t get_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Extract the 2048-byte user data payload from a raw 2352-byte data sector
// (Mode 1 -> offset 16; Mode 2 XA Form 1 -> offset 24).
static const uint8_t *sector_user_data(const uint8_t raw2352[2352]) {
	if (raw2352[15] == 0x02) return raw2352 + 24;
	return raw2352 + 16;
}

static int read_data_sector_2048(cd_drive_t *drv, uint32_t abs_lba, uint8_t out2048[2048]) {
	uint8_t raw[2352];
	if (cd_drive_read_raw(drv, abs_lba, 1, raw, 0, NULL, 0) != 0) {
		return -1;
	}
	memcpy(out2048, sector_user_data(raw), 2048);
	return 0;
}

static void copy_trimmed_ascii(const uint8_t *src, size_t len, char *dst, size_t dst_sz) {
	size_t n = 0;
	for (size_t i = 0; i < len && n + 1 < dst_sz; i++) {
		unsigned char c = src[i];
		if (c == 0) break;
		if (c >= 0x20 && c < 0x7F) {
			dst[n++] = (char)c;
		} else if (c == '\r' || c == '\n' || c == '\t') {
			dst[n++] = ' ';
		}
	}
	dst[n] = '\0';
	// Trim leading & trailing spaces
	char *p = dst;
	while (*p == ' ') p++;
	if (p != dst) memmove(dst, p, strlen(p) + 1);
	size_t l = strlen(dst);
	while (l > 0 && dst[l - 1] == ' ') dst[--l] = '\0';
}

// Search an ISO9660 root directory for `target_name` (case-insensitive, ignores ";1").
// Returns 0 if found with file LBA & size.
static int iso9660_find_root_file(cd_drive_t *drv, uint32_t data_base_lba,
                                  uint32_t root_lba, uint32_t root_size,
                                  const char *target_name,
                                  uint32_t *file_lba_out, uint32_t *file_size_out) {
	if (root_size == 0 || root_size > 65536U) root_size = 2048U;
	uint32_t nsec = (root_size + 2047U) / 2048U;
	if (nsec > 16U) nsec = 16U;

	uint8_t sec[2048];
	size_t tlen = strlen(target_name);

	for (uint32_t s = 0; s < nsec; s++) {
		if (read_data_sector_2048(drv, data_base_lba + root_lba + s, sec) != 0) break;
		size_t pos = 0;
		while (pos < 2048U) {
			uint8_t rec_len = sec[pos];
			if (rec_len == 0) break;
			if (pos + rec_len > 2048U || rec_len < 34) break;
			uint8_t id_len = sec[pos + 32];
			if (pos + 33U + id_len <= 2048U && id_len > 0) {
				char name[128];
				size_t clen = (id_len < sizeof(name) - 1) ? id_len : (sizeof(name) - 1);
				memcpy(name, sec + pos + 33, clen);
				name[clen] = '\0';
				char *semi = strchr(name, ';');
				if (semi) *semi = '\0';
				if (strlen(name) == tlen && strcasecmp(name, target_name) == 0) {
					if (file_lba_out)  *file_lba_out  = get_le32(sec + pos + 2);
					if (file_size_out) *file_size_out = get_le32(sec + pos + 10);
					return 0;
				}
			}
			pos += rec_len;
		}
	}
	return -1;
}

// Parse PSX SYSTEM.CNF to extract normalized serial like "SCUS-94182" from
// e.g. "BOOT = cdrom:\SCUS_941.82;1" or "BOOT=cdrom:\EXEC\SLUS_004.76;1"
static int parse_psx_system_cnf(const char *cnf, char *serial_out, size_t serial_sz) {
	const char *p = cnf;
	while (*p) {
		while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
		if (strncasecmp(p, "BOOT", 4) == 0) {
			const char *eq = strchr(p, '=');
			if (eq) {
				eq++;
				while (*eq == ' ' || *eq == '\t') eq++;
				// Read until newline/whitespace/semicolon
				char tok[128];
				size_t tl = 0;
				while (*eq && *eq != '\r' && *eq != '\n' && *eq != ';' &&
				       *eq != ' ' && *eq != '\t' && tl + 1 < sizeof(tok)) {
					tok[tl++] = *eq++;
				}
				tok[tl] = '\0';

				// Strip leading "cdrom:" and any folder separators '\' or '/'
				const char *base = tok;
				const char *col = strchr(base, ':');
				if (col) base = col + 1;
				const char *bs = strrchr(base, '\\');
				const char *fs = strrchr(base, '/');
				if (bs && bs + 1 > base) base = bs + 1;
				if (fs && fs + 1 > base) base = fs + 1;

				// Normalize: SLUS_004.76 -> SLUS-00476 (uppercase, '_' -> '-', drop '.')
				char norm[64];
				size_t nl = 0;
				for (const char *c = base; *c && nl + 1 < sizeof(norm); c++) {
					if (*c == '.') continue;
					if (*c == '_') norm[nl++] = '-';
					else           norm[nl++] = (char)toupper((unsigned char)*c);
				}
				norm[nl] = '\0';
				if (nl >= 6) {
					snprintf(serial_out, serial_sz, "%s", norm);
					return 0;
				}
			}
		}
		while (*p && *p != '\n') p++;
	}
	return -1;
}

static void set_system(disc_identity_t *id, disc_system_t sys,
                       const char *sys_name, const char *folder) {
	id->system = sys;
	snprintf(id->system_name, sizeof(id->system_name), "%s", sys_name);
	snprintf(id->mister_folder, sizeof(id->mister_folder), "%s", folder);
}

int disc_identify(cd_drive_t *drv, disc_identity_t *id_out) {
	memset(id_out, 0, sizeof(*id_out));
	id_out->num_tracks = drv->num_tracks;
	set_system(id_out, SYS_UNKNOWN, "Unknown CD-ROM", "CD_Rips");

	// Find first data track (Track 1 for PSX/Saturn/MegaCD/NeoGeo/3DO/CD-i,
	// often Track 2 for TurboGrafx-CD / PC Engine CD!)
	int data_idx = -1;
	for (int i = 0; i < drv->num_tracks; i++) {
		if (drv->track_type[i] != TRACK_AUDIO) {
			data_idx = i;
			break;
		}
	}

	if (data_idx < 0) {
		set_system(id_out, SYS_AUDIO_CD, "Audio CD (CD-DA)", "AudioCD");
		snprintf(id_out->internal_title, sizeof(id_out->internal_title),
		         "Audio CD (%d Tracks)", drv->num_tracks);
		return 0;
	}

	uint32_t base_lba = drv->track_start_lba[data_idx];
	id_out->data_track_bytes = (uint64_t)drv->track_frames[data_idx] * 2352ULL;

	uint8_t sec0[2048];
	uint8_t sec1[2048];
	uint8_t sec4[2048];
	uint8_t pvd[2048];
	int has_sec0 = (read_data_sector_2048(drv, base_lba + 0, sec0) == 0);
	int has_sec1 = (read_data_sector_2048(drv, base_lba + 1, sec1) == 0);
	int has_sec4 = (read_data_sector_2048(drv, base_lba + 4, sec4) == 0);
	int has_pvd  = (read_data_sector_2048(drv, base_lba + 16, pvd) == 0);

	// 1. Sega Saturn: LBA 0 starts with "SEGA SEGASATURN "
	if (has_sec0 && memcmp(sec0, "SEGA SEGASATURN ", 16) == 0) {
		set_system(id_out, SYS_SATURN, "Sega Saturn", "Saturn");
		copy_trimmed_ascii(sec0 + 0x20, 10, id_out->serial, sizeof(id_out->serial));
		copy_trimmed_ascii(sec0 + 0x60, 112, id_out->internal_title, sizeof(id_out->internal_title));
		if (has_pvd && pvd[0] == 0x01 && memcmp(pvd + 1, "CD001", 5) == 0) {
			copy_trimmed_ascii(pvd + 40, 32, id_out->volume_id, sizeof(id_out->volume_id));
		}
		return 0;
	}

	// 2. Sega Mega-CD / Sega CD: LBA 0 starts with "SEGADISCSYSTEM  " or "SEGABOOTDISC    "
	if (has_sec0 && (memcmp(sec0, "SEGADISCSYSTEM", 14) == 0 ||
	                 memcmp(sec0, "SEGABOOTDISC", 12) == 0)) {
		set_system(id_out, SYS_MEGACD, "Sega Mega-CD / Sega CD", "MegaCD");
		// Product code lives at 0x183..0x18D (or 0x180..0x18D)
		copy_trimmed_ascii(sec0 + 0x183, 11, id_out->serial, sizeof(id_out->serial));
		// Overseas title at 0x150..0x17F, fallback domestic 0x120..0x14F
		copy_trimmed_ascii(sec0 + 0x150, 48, id_out->internal_title, sizeof(id_out->internal_title));
		if (id_out->internal_title[0] == '\0') {
			copy_trimmed_ascii(sec0 + 0x120, 48, id_out->internal_title, sizeof(id_out->internal_title));
		}
		if (has_pvd && pvd[0] == 0x01 && memcmp(pvd + 1, "CD001", 5) == 0) {
			copy_trimmed_ascii(pvd + 40, 32, id_out->volume_id, sizeof(id_out->volume_id));
		}
		return 0;
	}

	// 3. 3DO: Opera filesystem header at LBA 0 (0x01 5A 5A 5A 5A 5A 01)
	if (has_sec0 && sec0[0] == 0x01 &&
	    sec0[1] == 0x5A && sec0[2] == 0x5A && sec0[3] == 0x5A &&
	    sec0[4] == 0x5A && sec0[5] == 0x5A && sec0[6] == 0x01) {
		set_system(id_out, SYS_3DO, "3DO", "3DO");
		copy_trimmed_ascii(sec0 + 0x28, 32, id_out->internal_title, sizeof(id_out->internal_title));
		copy_trimmed_ascii(sec0 + 0x28, 32, id_out->volume_id, sizeof(id_out->volume_id));
		return 0;
	}

	// 4. PC Engine CD / TurboGrafx-CD: Sector 1 contains "PC Engine CD-ROM SYSTEM"
	if (has_sec1 && memmem(sec1, 2048, "PC Engine CD-ROM SYSTEM", 23) != NULL) {
		set_system(id_out, SYS_TGFX16_CD, "TurboGrafx-16 / PC Engine CD", "TGFX16-CD");
		copy_trimmed_ascii(sec1 + 0x6A, 22, id_out->internal_title, sizeof(id_out->internal_title));
		return 0;
	}

	// 5. Philips CD-i: LBA 16 starts with 0x01 "CD-I "
	if (has_pvd && pvd[0] == 0x01 && memcmp(pvd + 1, "CD-I ", 5) == 0) {
		set_system(id_out, SYS_CDI, "Philips CD-i", "CD-i");
		copy_trimmed_ascii(pvd + 40, 32, id_out->volume_id, sizeof(id_out->volume_id));
		copy_trimmed_ascii(pvd + 40, 32, id_out->internal_title, sizeof(id_out->internal_title));
		return 0;
	}

	// 6. Standard ISO9660 discs (PlayStation, NeoGeo CD, etc.)
	if (has_pvd && pvd[0] == 0x01 && memcmp(pvd + 1, "CD001", 5) == 0) {
		char sys_id[64];
		copy_trimmed_ascii(pvd + 8, 32, sys_id, sizeof(sys_id));
		copy_trimmed_ascii(pvd + 40, 32, id_out->volume_id, sizeof(id_out->volume_id));

		uint32_t root_lba  = get_le32(pvd + 156 + 2);
		uint32_t root_size = get_le32(pvd + 156 + 10);

		// 6a. Sony PlayStation (PSX)
		int is_psx = (strstr(sys_id, "PLAYSTATION") != NULL);
		if (!is_psx && has_sec4 &&
		    (memmem(sec4, 2048, "Sony Computer Entertainment", 27) != NULL ||
		     memmem(sec4, 2048, "Licensed  by", 12) != NULL)) {
			is_psx = 1;
		}

		uint32_t cnf_lba = 0, cnf_size = 0;
		int has_cnf = (iso9660_find_root_file(drv, base_lba, root_lba, root_size,
		                                      "SYSTEM.CNF", &cnf_lba, &cnf_size) == 0);
		if (has_cnf) {
			uint8_t cnf_sec[2049];
			memset(cnf_sec, 0, sizeof(cnf_sec));
			if (read_data_sector_2048(drv, base_lba + cnf_lba, cnf_sec) == 0) {
				if (cnf_size < 2048U) cnf_sec[cnf_size] = '\0';
				if (strstr((char *)cnf_sec, "cdrom:") != NULL ||
				    strstr((char *)cnf_sec, "CDROM:") != NULL) {
					is_psx = 1;
				}
				parse_psx_system_cnf((const char *)cnf_sec, id_out->serial, sizeof(id_out->serial));
			}
		}

		if (is_psx) {
			set_system(id_out, SYS_PSX, "Sony PlayStation", "PSX");
			if (id_out->volume_id[0]) {
				snprintf(id_out->internal_title, sizeof(id_out->internal_title), "%s", id_out->volume_id);
			}
			return 0;
		}

		// 6b. SNK Neo Geo CD (IPL.TXT + BIB.TXT/ABS.TXT/CPY.TXT)
		uint32_t ipl_lba = 0, ipl_size = 0;
		uint32_t bib_lba = 0, bib_size = 0;
		if (iso9660_find_root_file(drv, base_lba, root_lba, root_size,
		                           "IPL.TXT", &ipl_lba, &ipl_size) == 0) {
			set_system(id_out, SYS_NEOGEO_CD, "SNK Neo Geo CD", "NeoGeo-CD");
			if (iso9660_find_root_file(drv, base_lba, root_lba, root_size,
			                           "BIB.TXT", &bib_lba, &bib_size) == 0) {
				uint8_t bib_sec[2048];
				if (read_data_sector_2048(drv, base_lba + bib_lba, bib_sec) == 0) {
					size_t lim = (bib_size > 0 && bib_size < 120) ? bib_size : 120;
					copy_trimmed_ascii(bib_sec, lim, id_out->internal_title, sizeof(id_out->internal_title));
				}
			}
			if (id_out->internal_title[0] == '\0' && id_out->volume_id[0]) {
				snprintf(id_out->internal_title, sizeof(id_out->internal_title), "%s", id_out->volume_id);
			}
			return 0;
		}

		// Generic ISO9660 fallback
		if (id_out->volume_id[0]) {
			snprintf(id_out->internal_title, sizeof(id_out->internal_title), "%s", id_out->volume_id);
		}
	}

	return 0;
}

static void sanitize_fat_name(const char *in, char *out, size_t out_sz) {
	size_t n = 0;
	for (const char *p = in; *p && n + 1 < out_sz; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 0x20 || c >= 0x7F) continue;
		if (c == '/' || c == '\\' || c == ':' || c == '*' ||
		    c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
			if (c == ':' && n > 0 && out[n - 1] != ' ') {
				if (n + 2 < out_sz) { out[n++] = ' '; out[n++] = '-'; }
			} else if (c == ':') {
				out[n++] = '-';
			}
			continue;
		}
		if (c == ' ' && n > 0 && out[n - 1] == ' ') continue;
		out[n++] = (char)c;
	}
	out[n] = '\0';
	while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = '\0';
	if (out[0] == '\0') snprintf(out, out_sz, "Unknown_Disc");
}

void disc_sanitize_names(disc_identity_t *id) {
	char clean[256];
	sanitize_fat_name(id->resolved_title, clean, sizeof(clean));
	snprintf(id->resolved_title, sizeof(id->resolved_title), "%s", clean);

	// Derive subfolder name: truncate at " (Disc " / " (Disk " so multi-disc games
	// (including ones with per-disc trailing tags like "(Disc 1) (Leon)" / "(Disc 2) (Claire)")
	// all land cleanly in the same shared game subfolder for MiSTer saves!
	snprintf(id->folder_name, sizeof(id->folder_name), "%s", clean);
	char *p = strcasestr(id->folder_name, " (Disc ");
	if (!p) p = strcasestr(id->folder_name, " (Disk ");
	if (p) {
		*p = '\0';
		size_t l = strlen(id->folder_name);
		while (l > 0 && id->folder_name[l - 1] == ' ') id->folder_name[--l] = '\0';
	}
	if (id->folder_name[0] == '\0') {
		snprintf(id->folder_name, sizeof(id->folder_name), "%s", id->resolved_title);
	}
}

void disc_resolve_title(disc_identity_t *id, const char *lookup_script_path, int allow_online) {
	// Default fallback title before online lookup
	if (id->internal_title[0]) {
		snprintf(id->resolved_title, sizeof(id->resolved_title), "%s", id->internal_title);
		snprintf(id->lookup_source, sizeof(id->lookup_source), "Disc Header");
	} else if (id->volume_id[0]) {
		snprintf(id->resolved_title, sizeof(id->resolved_title), "%s", id->volume_id);
		snprintf(id->lookup_source, sizeof(id->lookup_source), "ISO9660 Volume");
	} else if (id->serial[0]) {
		snprintf(id->resolved_title, sizeof(id->resolved_title), "%s", id->serial);
		snprintf(id->lookup_source, sizeof(id->lookup_source), "Disc Serial");
	} else {
		snprintf(id->resolved_title, sizeof(id->resolved_title), "%s_Disc", id->mister_folder);
		snprintf(id->lookup_source, sizeof(id->lookup_source), "Fallback");
	}

	// Invoke chd_lookup.py (via fork+exec pipe, no shell injection!) if present
	struct stat st;
	if (lookup_script_path && lookup_script_path[0] && stat(lookup_script_path, &st) == 0 &&
	    id->system != SYS_UNKNOWN && id->system != SYS_AUDIO_CD) {
		int pfd[2];
		if (pipe(pfd) == 0) {
			pid_t pid = fork();
			if (pid == 0) {
				close(pfd[0]);
				dup2(pfd[1], STDOUT_FILENO);
				close(pfd[1]);
				int devnull = open("/dev/null", O_WRONLY);
				if (devnull >= 0) {
					dup2(devnull, STDERR_FILENO);
					close(devnull);
				}
				char size_str[32], trk_str[16];
				snprintf(size_str, sizeof(size_str), "%llu", (unsigned long long)id->data_track_bytes);
				snprintf(trk_str, sizeof(trk_str), "%d", id->num_tracks);

				const char *argv[16];
				int a = 0;
				argv[a++] = "python3";
				argv[a++] = lookup_script_path;
				argv[a++] = "--system";
				argv[a++] = id->mister_folder;
				argv[a++] = "--serial";
				argv[a++] = id->serial;
				argv[a++] = "--title";
				argv[a++] = id->internal_title;
				argv[a++] = "--size";
				argv[a++] = size_str;
				argv[a++] = "--tracks";
				argv[a++] = trk_str;
				if (!allow_online) argv[a++] = "--offline";
				argv[a++] = NULL;
				execvp("python3", (char *const *)argv);
				_exit(127);
			} else if (pid > 0) {
				close(pfd[1]);
				char buf[512];
				size_t tot = 0;
				ssize_t n;
				while (tot + 1 < sizeof(buf) && (n = read(pfd[0], buf + tot, sizeof(buf) - 1 - tot)) > 0) {
					tot += (size_t)n;
				}
				buf[tot] = '\0';
				close(pfd[0]);
				int status = 0;
				waitpid(pid, &status, 0);

				if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && tot > 0) {
					// Output format: "<source>\t<title>\n"
					char *nl = strchr(buf, '\n');
					if (nl) *nl = '\0';
					char *tab = strchr(buf, '\t');
					if (tab && tab[1] != '\0') {
						*tab = '\0';
						snprintf(id->lookup_source, sizeof(id->lookup_source), "%s", buf);
						snprintf(id->resolved_title, sizeof(id->resolved_title), "%s", tab + 1);
					}
				}
			} else {
				close(pfd[0]);
				close(pfd[1]);
			}
		}
	}

	disc_sanitize_names(id);
}

// ============================================================================
// MiSTer Drive Priority & Rip Destination Resolution
// ============================================================================

static const char *const k_mister_roots[] = {
	"/media/usb0",
	"/media/usb1",
	"/media/usb2",
	"/media/usb3",
	"/media/usb4",
	"/media/usb5",
	"/media/network",
	"/media/fat/cifs",
	"/media/fat"
};
static const int k_num_mister_roots = (int)(sizeof(k_mister_roots) / sizeof(k_mister_roots[0]));

static int is_dir(const char *path) {
	struct stat st;
	return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

// Check whether `path` is a distinct mount point from its parent (or has a games/ subdir).
// Prevents treating an empty unmounted /media/usb1 stub directory on rootfs as an active USB drive.
static int is_active_mister_root(const char *root) {
	struct stat st, pst;
	if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;

	// If <root>/games exists, definitely active!
	char gpath[256];
	snprintf(gpath, sizeof(gpath), "%s/games", root);
	if (is_dir(gpath)) return 1;

	// Otherwise check if it's a mounted filesystem (different st_dev from parent dir)
	char parent[256];
	snprintf(parent, sizeof(parent), "%s", root);
	char *sl = strrchr(parent, '/');
	if (sl && sl != parent) {
		*sl = '\0';
	} else {
		snprintf(parent, sizeof(parent), "/");
	}
	if (stat(parent, &pst) == 0 && st.st_dev != pst.st_dev) {
		return 1;
	}
	return 0;
}

static uint64_t get_free_bytes(const char *path) {
	struct statvfs sv;
	if (statvfs(path, &sv) != 0) return 0;
	return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}

int disc_enumerate_mister_drives(rip_drive_info_t *out, int max_out) {
	int count = 0;
	for (int i = 0; i < k_num_mister_roots && count < max_out; i++) {
		const char *root = k_mister_roots[i];
		if (!is_active_mister_root(root)) continue;
		uint64_t fb = get_free_bytes(root);
		double gib = (double)fb / (1024.0 * 1024.0 * 1024.0);
		snprintf(out[count].root_path, sizeof(out[count].root_path), "%s", root);
		out[count].free_bytes = fb;
		if (gib >= 1.0) {
			snprintf(out[count].label, sizeof(out[count].label), "%s (%.1f GiB free)", root, gib);
		} else {
			double mib = (double)fb / (1024.0 * 1024.0);
			snprintf(out[count].label, sizeof(out[count].label), "%s (%.0f MiB free)", root, mib);
		}
		count++;
	}
	return count;
}

void disc_normalize_drive_arg(const char *arg, char *out, size_t out_sz) {
	if (!arg || !arg[0]) {
		out[0] = '\0';
		return;
	}
	if (strcasecmp(arg, "fat") == 0 || strcasecmp(arg, "sd") == 0 || strcasecmp(arg, "sdcard") == 0) {
		snprintf(out, out_sz, "/media/fat");
	} else if (strcasecmp(arg, "cifs") == 0) {
		snprintf(out, out_sz, "/media/fat/cifs");
	} else if (strcasecmp(arg, "network") == 0 || strcasecmp(arg, "net") == 0) {
		snprintf(out, out_sz, "/media/network");
	} else if (strncasecmp(arg, "usb", 3) == 0 && arg[3] >= '0' && arg[3] <= '5' && arg[4] == '\0') {
		snprintf(out, out_sz, "/media/usb%c", arg[3]);
	} else {
		snprintf(out, out_sz, "%s", arg);
		size_t l = strlen(out);
		while (l > 1 && out[l - 1] == '/') out[--l] = '\0';
	}
}

// Given a specific drive root (e.g. "/media/usb0" or "/media/fat"), pick the system directory:
//   1) <root>/<System> if it already exists
//   2) <root>/games/<System> otherwise
static void resolve_under_drive_root(const char *root, const char *sys_folder,
                                     char *sys_dir_out, size_t sys_dir_sz) {
	char direct[CUE_PATH_MAX];
	snprintf(direct, sizeof(direct), "%s/%s", root, sys_folder);
	if (is_dir(direct)) {
		snprintf(sys_dir_out, sys_dir_sz, "%s", direct);
		return;
	}
	snprintf(sys_dir_out, sys_dir_sz, "%s/games/%s", root, sys_folder);
}

void disc_resolve_rip_dir(const disc_identity_t *id,
                          rip_dest_mode_t mode,
                          const char *drive_root,
                          const char *explicit_dir,
                          char *out_dir, size_t out_dir_sz,
                          char *mode_desc, size_t mode_desc_sz) {
	// 1. Explicit exact folder mode (never appends <System>)
	if (mode == RIP_DEST_EXPLICIT && explicit_dir && explicit_dir[0]) {
		char clean_base[CUE_PATH_MAX];
		snprintf(clean_base, sizeof(clean_base), "%s", explicit_dir);
		size_t l = strlen(clean_base);
		while (l > 1 && clean_base[l - 1] == '/') clean_base[--l] = '\0';
		snprintf(out_dir, out_dir_sz, "%s/%s", clean_base, id->folder_name);
		if (mode_desc && mode_desc_sz > 0) {
			snprintf(mode_desc, mode_desc_sz, "Explicit Path (%s)", clean_base);
		}
		return;
	}

	// 2. Specific drive root + auto-detected console <System>
	if (mode == RIP_DEST_DRIVE && drive_root && drive_root[0]) {
		char norm_root[CUE_PATH_MAX];
		disc_normalize_drive_arg(drive_root, norm_root, sizeof(norm_root));
		char sys_dir[CUE_PATH_MAX];
		resolve_under_drive_root(norm_root, id->mister_folder, sys_dir, sizeof(sys_dir));
		snprintf(out_dir, out_dir_sz, "%s/%s", sys_dir, id->folder_name);
		if (mode_desc && mode_desc_sz > 0) {
			snprintf(mode_desc, mode_desc_sz, "Drive (%s) + Auto-System (%s)",
			         norm_root, id->mister_folder);
		}
		return;
	}

	// 3. Official MiSTer Main_MiSTer Priority Order:
	//    /media/usb0..5 -> /media/network -> /media/fat/cifs -> /media/fat
	//    Pass A: first root where <root>/<System> or <root>/games/<System> already exists
	for (int i = 0; i < k_num_mister_roots; i++) {
		const char *root = k_mister_roots[i];
		if (!is_active_mister_root(root)) continue;
		char cand[CUE_PATH_MAX];
		snprintf(cand, sizeof(cand), "%s/%s", root, id->mister_folder);
		if (is_dir(cand)) {
			snprintf(out_dir, out_dir_sz, "%s/%s", cand, id->folder_name);
			if (mode_desc && mode_desc_sz > 0) {
				snprintf(mode_desc, mode_desc_sz, "MiSTer Priority (%s -> %s)", root, id->mister_folder);
			}
			return;
		}
		snprintf(cand, sizeof(cand), "%s/games/%s", root, id->mister_folder);
		if (is_dir(cand)) {
			snprintf(out_dir, out_dir_sz, "%s/%s", cand, id->folder_name);
			if (mode_desc && mode_desc_sz > 0) {
				snprintf(mode_desc, mode_desc_sz, "MiSTer Priority (%s/games -> %s)", root, id->mister_folder);
			}
			return;
		}
	}

	// Pass B: first active root with a games/ directory (e.g. for new system folder like AudioCD)
	for (int i = 0; i < k_num_mister_roots; i++) {
		const char *root = k_mister_roots[i];
		char gdir[CUE_PATH_MAX];
		snprintf(gdir, sizeof(gdir), "%s/games", root);
		if (is_dir(gdir)) {
			snprintf(out_dir, out_dir_sz, "%s/%s/%s", gdir, id->mister_folder, id->folder_name);
			if (mode_desc && mode_desc_sz > 0) {
				snprintf(mode_desc, mode_desc_sz, "MiSTer Priority (%s/games -> new %s)", root, id->mister_folder);
			}
			return;
		}
	}

	// Pass C: host / non-MiSTer fallback
	snprintf(out_dir, out_dir_sz, "./%s/%s", id->mister_folder, id->folder_name);
	if (mode_desc && mode_desc_sz > 0) {
		snprintf(mode_desc, mode_desc_sz, "Local Fallback (./%s)", id->mister_folder);
	}
}
