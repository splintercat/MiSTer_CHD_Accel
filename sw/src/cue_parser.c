#define _GNU_SOURCE
#include "cue_parser.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int safe_join_path(const char *dir, const char *name, char *out, size_t out_sz) {
	int n = snprintf(out, out_sz, "%s/%s", dir, name);
	if (n < 0 || (size_t)n >= out_sz) return -1;
	return 0;
}

static int same_file_path(const char *a, const char *b) {
	if (strcmp(a, b) == 0) return 1;
	struct stat sa, sb;
	if (stat(a, &sa) == 0 && stat(b, &sb) == 0) {
		return (sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
	}
	return 0;
}

static int ends_with_ci(const char *s, const char *suffix) {
	size_t sl = strlen(s), sufl = strlen(suffix);
	if (sl < sufl) return 0;
	return strcasecmp(s + sl - sufl, suffix) == 0;
}

static char *trim_ws(char *s) {
	while (*s && isspace((unsigned char)*s)) s++;
	size_t len = strlen(s);
	while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
	return s;
}

static int parse_msf(const char *s, uint32_t *frames_out) {
	unsigned m = 0, sec = 0, f = 0;
	if (sscanf(s, "%u:%u:%u", &m, &sec, &f) != 3) return -1;
	if (m > 9999U || sec >= 60U || f >= 75U) return -1;
	*frames_out = (m * 60U + sec) * 75U + f;
	return 0;
}

// Resolve filename inside dir (case-insensitive fallback if exact path doesn't exist).
// Uses lstat() so symlinks cannot escape `dir` into arbitrary host files.
static int resolve_bin_path(const char *dir, const char *raw_name, char *out, size_t out_sz) {
	if (!raw_name || !raw_name[0]) return -1;
	// Reject path traversal for safety (especially before safe-delete)
	if (strstr(raw_name, "..") != NULL) return -1;

	// Strip any Windows drive/directory prefix if a badly-authored CUE included one
	const char *base = raw_name;
	const char *p1 = strrchr(base, '/');
	const char *p2 = strrchr(base, '\\');
	if (p1 && p1 + 1 > base) base = p1 + 1;
	if (p2 && p2 + 1 > base) base = p2 + 1;
	if (!base[0] || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) return -1;

	// Try exact match first (reject symlinks via lstat)
	if (safe_join_path(dir, base, out, out_sz) != 0) return -1;
	struct stat st;
	if (lstat(out, &st) == 0 && S_ISREG(st.st_mode)) return 0;

	// Case-insensitive directory scan fallback
	DIR *d = opendir(dir);
	if (!d) return -1;
	struct dirent *ent;
	int found = -1;
	while ((ent = readdir(d)) != NULL) {
		if (strcasecmp(ent->d_name, base) == 0) {
			if (safe_join_path(dir, ent->d_name, out, out_sz) != 0) continue;
			if (lstat(out, &st) == 0 && S_ISREG(st.st_mode)) {
				found = 0;
				break;
			}
		}
	}
	closedir(d);
	return found;
}

const char *cue_track_type_str(cue_track_type_t t) {
	switch (t) {
		case TRACK_MODE1_2048: return "MODE1";
		case TRACK_MODE1_2352: return "MODE1_RAW";
		case TRACK_MODE2_2352: return "MODE2_RAW";
		case TRACK_MODE2_2336: return "MODE2";
		case TRACK_AUDIO:      return "AUDIO";
	}
	return "MODE1_RAW";
}

const char *cue_track_pgtype_str(cue_track_type_t t) {
	switch (t) {
		case TRACK_AUDIO:      return "VAUDIO";
		case TRACK_MODE2_2352:
		case TRACK_MODE2_2336: return "MODE2";
		default:               return "MODE1";
	}
}

static void split_path_and_name(const char *src_path, cue_disc_t *disc, const char *ext) {
	const char *slash = strrchr(src_path, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - src_path);
		if (dlen == 0) {
			snprintf(disc->base_dir, sizeof(disc->base_dir), "/");
		} else {
			if (dlen >= sizeof(disc->base_dir)) dlen = sizeof(disc->base_dir) - 1;
			memcpy(disc->base_dir, src_path, dlen);
			disc->base_dir[dlen] = '\0';
		}
		snprintf(disc->disc_name, sizeof(disc->disc_name), "%s", slash + 1);
	} else {
		snprintf(disc->base_dir, sizeof(disc->base_dir), ".");
		snprintf(disc->disc_name, sizeof(disc->disc_name), "%s", src_path);
	}
	size_t nlen = strlen(disc->disc_name);
	size_t elen = strlen(ext);
	if (nlen > elen && strcasecmp(disc->disc_name + nlen - elen, ext) == 0) {
		disc->disc_name[nlen - elen] = '\0';
	}
}

static int iso_parse(const char *iso_path, cue_disc_t *disc, char *errbuf, size_t errlen) {
	memset(disc, 0, sizeof(*disc));
	int pn = snprintf(disc->cue_path, sizeof(disc->cue_path), "%s", iso_path);
	if (pn < 0 || (size_t)pn >= sizeof(disc->cue_path)) {
		snprintf(errbuf, errlen, "ISO path too long");
		return -1;
	}
	split_path_and_name(iso_path, disc, ".iso");
	disc->is_iso = 1;

	int fd = open(iso_path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0) {
		snprintf(errbuf, errlen, "Cannot open ISO '%s': %s", iso_path, strerror(errno));
		return -1;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		snprintf(errbuf, errlen, "ISO '%s' is not a regular file", iso_path);
		close(fd);
		return -1;
	}
	uint64_t fsize = (uint64_t)st.st_size;
	if (fsize < 2048ULL) {
		snprintf(errbuf, errlen, "ISO file '%s' is too small (%llu bytes)",
		         iso_path, (unsigned long long)fsize);
		close(fd);
		return -1;
	}

	// Inspect first 16 bytes to detect raw 2352-byte CD images vs standard 2048-byte ISO
	static const uint8_t cd_sync[12] = {
		0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
	};
	uint8_t hdr16[16];
	memset(hdr16, 0, sizeof(hdr16));
	ssize_t got = pread(fd, hdr16, sizeof(hdr16), 0);
	close(fd);
	if (got < 16) {
		snprintf(errbuf, errlen, "Failed reading header of ISO '%s'", iso_path);
		return -1;
	}

	cue_track_type_t tr_type = TRACK_MODE1_2048;
	uint32_t sector_size = 2048U;
	if (memcmp(hdr16, cd_sync, 12) == 0 && fsize >= 2352ULL && (fsize % 2352ULL) == 0) {
		sector_size = 2352U;
		tr_type = (hdr16[15] == 0x02) ? TRACK_MODE2_2352 : TRACK_MODE1_2352;
	}

	uint64_t frames64 = fsize / sector_size;
	if (frames64 == 0 || frames64 > CUE_MAX_TOTAL_FRAMES) {
		snprintf(errbuf, errlen, "ISO '%s' exceeds maximum CD frame limit (%llu frames)",
		         iso_path, (unsigned long long)frames64);
		return -1;
	}

	disc->num_files = 1;
	snprintf(disc->files[0].path, sizeof(disc->files[0].path), "%s", iso_path);
	disc->files[0].size_bytes = fsize;
	disc->total_source_bytes  = fsize;

	disc->num_tracks = 1;
	cue_track_t *tr  = &disc->tracks[0];
	memset(tr, 0, sizeof(*tr));
	tr->track_num         = 1;
	tr->type              = tr_type;
	tr->file_index        = 0;
	tr->file_offset_bytes = 0;
	tr->sector_size       = sector_size;
	tr->frames            = (uint32_t)frames64;
	uint32_t rem          = tr->frames % 4U;
	tr->pad_frames        = (rem == 0U) ? 0U : (4U - rem);
	tr->chd_start_frame   = 0;

	disc->total_frames = tr->frames + tr->pad_frames;
	return 0;
}

int cue_parse(const char *cue_path, cue_disc_t *disc, char *errbuf, size_t errlen) {
	if (ends_with_ci(cue_path, ".iso")) {
		return iso_parse(cue_path, disc, errbuf, errlen);
	}

	memset(disc, 0, sizeof(*disc));
	int pn = snprintf(disc->cue_path, sizeof(disc->cue_path), "%s", cue_path);
	if (pn < 0 || (size_t)pn >= sizeof(disc->cue_path)) {
		snprintf(errbuf, errlen, "CUE path too long");
		return -1;
	}
	split_path_and_name(cue_path, disc, ".cue");

	int cfd = open(cue_path, O_RDONLY | O_NOFOLLOW);
	if (cfd < 0) {
		snprintf(errbuf, errlen, "Cannot open CUE '%s': %s", cue_path, strerror(errno));
		return -1;
	}
	struct stat cst;
	if (fstat(cfd, &cst) != 0 || !S_ISREG(cst.st_mode)) {
		snprintf(errbuf, errlen, "CUE '%s' is not a regular file", cue_path);
		close(cfd);
		return -1;
	}
	FILE *fp = fdopen(cfd, "r");
	if (!fp) {
		snprintf(errbuf, errlen, "Cannot open CUE '%s': %s", cue_path, strerror(errno));
		close(cfd);
		return -1;
	}

	char line[2048];
	int cur_file_idx  = -1;
	int cur_track_idx = -1;
	int line_num      = 0;

	while (fgets(line, sizeof(line), fp) != NULL) {
		line_num++;
		// Strip UTF-8 BOM on line 1 if present
		char *s = line;
		if (line_num == 1 && (unsigned char)s[0] == 0xEF &&
		    (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
			s += 3;
		}
		s = trim_ws(s);
		if (*s == '\0') continue;

		if (strncasecmp(s, "FILE ", 5) == 0) {
			char *p = trim_ws(s + 5);
			char fname[CUE_PATH_MAX];
			if (*p == '"') {
				p++;
				char *endq = strchr(p, '"');
				if (!endq) {
					snprintf(errbuf, errlen, "Line %d: unterminated quote in FILE", line_num);
					fclose(fp);
					return -1;
				}
				size_t fl = (size_t)(endq - p);
				if (fl >= sizeof(fname)) fl = sizeof(fname) - 1;
				memcpy(fname, p, fl);
				fname[fl] = '\0';
			} else {
				char *sp = p;
				while (*sp && !isspace((unsigned char)*sp)) sp++;
				size_t fl = (size_t)(sp - p);
				if (fl >= sizeof(fname)) fl = sizeof(fname) - 1;
				memcpy(fname, p, fl);
				fname[fl] = '\0';
			}

			char full_path[CUE_PATH_MAX];
			if (resolve_bin_path(disc->base_dir, fname, full_path, sizeof(full_path)) != 0) {
				snprintf(errbuf, errlen, "Line %d: missing BIN file '%s' in '%s'",
				         line_num, fname, disc->base_dir);
				fclose(fp);
				return -1;
			}

			struct stat st;
			if (lstat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) {
				snprintf(errbuf, errlen, "Line %d: invalid BIN file '%s'", line_num, full_path);
				fclose(fp);
				return -1;
			}

			// Deduplicate identical file references (handles exFAT case variations via inode)
			int found_idx = -1;
			for (int i = 0; i < disc->num_files; i++) {
				if (same_file_path(disc->files[i].path, full_path)) {
					found_idx = i;
					break;
				}
			}
			if (found_idx < 0) {
				if (disc->num_files >= CUE_MAX_FILES) {
					snprintf(errbuf, errlen, "Too many FILE entries (>%d)", CUE_MAX_FILES);
					fclose(fp);
					return -1;
				}
				found_idx = disc->num_files++;
				snprintf(disc->files[found_idx].path, sizeof(disc->files[found_idx].path), "%s", full_path);
				disc->files[found_idx].size_bytes = (uint64_t)st.st_size;
				disc->total_source_bytes += (uint64_t)st.st_size;
			}
			cur_file_idx = found_idx;
		} else if (strncasecmp(s, "TRACK ", 6) == 0) {
			if (cur_file_idx < 0) {
				snprintf(errbuf, errlen, "Line %d: TRACK before FILE", line_num);
				fclose(fp);
				return -1;
			}
			if (disc->num_tracks >= CUE_MAX_TRACKS) {
				snprintf(errbuf, errlen, "Too many tracks (>%d)", CUE_MAX_TRACKS);
				fclose(fp);
				return -1;
			}
			int tnum = 0;
			char ttype[64] = {0};
			if (sscanf(s + 6, "%d %63s", &tnum, ttype) != 2) {
				snprintf(errbuf, errlen, "Line %d: malformed TRACK directive", line_num);
				fclose(fp);
				return -1;
			}
			cur_track_idx = disc->num_tracks++;
			cue_track_t *tr = &disc->tracks[cur_track_idx];
			memset(tr, 0, sizeof(*tr));
			tr->track_num  = tnum;
			tr->file_index = cur_file_idx;

			if (strcasecmp(ttype, "MODE1/2352") == 0) {
				tr->type        = TRACK_MODE1_2352;
				tr->sector_size = 2352;
			} else if (strcasecmp(ttype, "MODE1/2048") == 0) {
				tr->type        = TRACK_MODE1_2048;
				tr->sector_size = 2048;
			} else if (strcasecmp(ttype, "MODE2/2352") == 0) {
				tr->type        = TRACK_MODE2_2352;
				tr->sector_size = 2352;
			} else if (strcasecmp(ttype, "MODE2/2336") == 0) {
				tr->type        = TRACK_MODE2_2336;
				tr->sector_size = 2336;
			} else if (strcasecmp(ttype, "AUDIO") == 0) {
				tr->type        = TRACK_AUDIO;
				tr->sector_size = 2352;
			} else {
				snprintf(errbuf, errlen, "Line %d: unsupported TRACK type '%s'", line_num, ttype);
				fclose(fp);
				return -1;
			}
		} else if (strncasecmp(s, "PREGAP ", 7) == 0 && cur_track_idx >= 0) {
			uint32_t f = 0;
			if (parse_msf(trim_ws(s + 7), &f) != 0) {
				snprintf(errbuf, errlen, "Line %d: invalid PREGAP MSF", line_num);
				fclose(fp);
				return -1;
			}
			disc->tracks[cur_track_idx].pregap_zero_frames = f;
		} else if (strncasecmp(s, "POSTGAP ", 8) == 0 && cur_track_idx >= 0) {
			uint32_t f = 0;
			if (parse_msf(trim_ws(s + 8), &f) != 0) {
				snprintf(errbuf, errlen, "Line %d: invalid POSTGAP MSF", line_num);
				fclose(fp);
				return -1;
			}
			disc->tracks[cur_track_idx].postgap_frames = f;
		} else if (strncasecmp(s, "INDEX ", 6) == 0 && cur_track_idx >= 0) {
			int idx_num = 0;
			char msf_str[32] = {0};
			if (sscanf(s + 6, "%d %31s", &idx_num, msf_str) != 2) continue;
			uint32_t f = 0;
			if (parse_msf(msf_str, &f) != 0) {
				snprintf(errbuf, errlen, "Line %d: invalid INDEX MSF '%s'", line_num, msf_str);
				fclose(fp);
				return -1;
			}
			cue_track_t *tr = &disc->tracks[cur_track_idx];
			if (idx_num == 0) {
				tr->has_index00   = 1;
				tr->index00_bytes = (uint64_t)f * tr->sector_size;
			} else if (idx_num == 1) {
				tr->index01_bytes = (uint64_t)f * tr->sector_size;
			}
		}
	}
	fclose(fp);

	if (disc->num_tracks == 0) {
		snprintf(errbuf, errlen, "CUE file '%s' contains no tracks", cue_path);
		return -1;
	}

	// Compute frame counts, offsets, pregaps, and 4-frame CHD padding per track
	uint32_t chd_frame_cursor = 0;
	for (int i = 0; i < disc->num_tracks; i++) {
		cue_track_t *tr = &disc->tracks[i];
		uint64_t start_bytes = tr->has_index00 ? tr->index00_bytes : tr->index01_bytes;
		uint64_t file_size = disc->files[tr->file_index].size_bytes;
		uint64_t end_bytes = file_size;

		// If next track shares the same .bin file, this track ends where next track begins
		if (i + 1 < disc->num_tracks && disc->tracks[i + 1].file_index == tr->file_index) {
			cue_track_t *nxt = &disc->tracks[i + 1];
			end_bytes = nxt->has_index00 ? nxt->index00_bytes : nxt->index01_bytes;
		}

		if (end_bytes > file_size || end_bytes < start_bytes) {
			snprintf(errbuf, errlen, "Track %d: invalid byte range (%llu..%llu, file=%llu)",
			         tr->track_num, (unsigned long long)start_bytes,
			         (unsigned long long)end_bytes, (unsigned long long)file_size);
			return -1;
		}

		uint64_t data_bytes = end_bytes - start_bytes;
		uint64_t frames64   = data_bytes / tr->sector_size;
		if (frames64 == 0) {
			snprintf(errbuf, errlen, "Track %d: file range smaller than one sector", tr->track_num);
			return -1;
		}
		if (frames64 > CUE_MAX_TOTAL_FRAMES) {
			snprintf(errbuf, errlen, "Track %d: exceeds maximum CD frame limit (%llu frames)",
			         tr->track_num, (unsigned long long)frames64);
			return -1;
		}
		uint32_t file_frames = (uint32_t)frames64;

		tr->file_offset_bytes = start_bytes;
		uint32_t idx_pregap = 0;
		if (tr->has_index00 && tr->index01_bytes >= tr->index00_bytes) {
			uint64_t pg64 = (tr->index01_bytes - tr->index00_bytes) / tr->sector_size;
			if (pg64 > file_frames) {
				snprintf(errbuf, errlen, "Track %d: INDEX 01 exceeds track bounds", tr->track_num);
				return -1;
			}
			idx_pregap = (uint32_t)pg64;
		}
		tr->pregap_frames = tr->pregap_zero_frames + idx_pregap;
		// In CHD CHT2: FRAMES = frames actually stored in CHD (from INDEX 00/01 in file + pregap_zero if stored).
		// Match chdman createcd: file frames + explicit PREGAP zero frames are stored in CHD if pregap_zero > 0?
		// Actually chdman stores explicit PREGAP as metadata PREGAP:N without storing empty frames in the stream
		// (only INDEX 00->01 in-file frames are in the stream and counted in FRAMES with PREGAP:idx_pregap).
		// When PREGAP is explicit (not in file), FRAMES = file_frames and PREGAP = pregap_zero_frames.
		tr->frames          = file_frames;
		uint32_t rem        = tr->frames % 4U;
		tr->pad_frames      = (rem == 0) ? 0U : (4U - rem);
		tr->chd_start_frame = chd_frame_cursor;
		if (tr->frames + tr->pad_frames > CUE_MAX_TOTAL_FRAMES - chd_frame_cursor) {
			snprintf(errbuf, errlen, "CUE disc exceeds maximum CD frame limit (%u frames)",
			         CUE_MAX_TOTAL_FRAMES);
			return -1;
		}
		chd_frame_cursor   += tr->frames + tr->pad_frames;
	}

	if (chd_frame_cursor == 0) {
		snprintf(errbuf, errlen, "CUE file '%s' contains zero frames", cue_path);
		return -1;
	}
	disc->total_frames = chd_frame_cursor;
	return 0;
}

static int cue_list_push(cue_list_t *list, const char *path) {
	if (list->count == list->cap) {
		size_t ncap = (list->cap == 0) ? 32 : list->cap * 2;
		char **np = (char **)realloc(list->paths, ncap * sizeof(char *));
		if (!np) return -1;
		list->paths = np;
		list->cap   = ncap;
	}
	list->paths[list->count] = strdup(path);
	if (!list->paths[list->count]) return -1;
	list->count++;
	return 0;
}

static int cmp_strptr(const void *a, const void *b) {
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;
	return strcmp(sa, sb);
}

static int scan_walk(const char *dir_path, int recursive, int depth, cue_list_t *list) {
	if (depth > CUE_MAX_SCAN_DEPTH) return 0;
	DIR *d = opendir(dir_path);
	if (!d) return -1;

	cue_list_t local_cues;
	cue_list_t local_isos;
	memset(&local_cues, 0, sizeof(local_cues));
	memset(&local_isos, 0, sizeof(local_isos));

	struct dirent *ent;
	char child[CUE_PATH_MAX];
	int rc = 0;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
		if (ent->d_name[0] == '.') continue; // skip hidden dirs like .chd_accel

		if (safe_join_path(dir_path, ent->d_name, child, sizeof(child)) != 0) continue;
		struct stat st;
		if (lstat(child, &st) != 0) continue;

		if (S_ISDIR(st.st_mode)) {
			if (recursive) {
				scan_walk(child, recursive, depth + 1, list);
			}
		} else if (S_ISREG(st.st_mode)) {
			if (ends_with_ci(ent->d_name, ".cue")) {
				if (cue_list_push(&local_cues, child) != 0) { rc = -1; break; }
			} else if (ends_with_ci(ent->d_name, ".iso")) {
				if (cue_list_push(&local_isos, child) != 0) { rc = -1; break; }
			}
		}
	}
	closedir(d);

	if (rc == 0) {
		// Push all .cue files in this directory
		for (size_t i = 0; i < local_cues.count; i++) {
			if (cue_list_push(list, local_cues.paths[i]) != 0) { rc = -1; break; }
		}
	}

	// Push standalone .iso files (skip any .iso already referenced by a .cue in this folder)
	if (rc == 0 && local_isos.count > 0) {
		uint8_t *iso_owned = (uint8_t *)calloc(local_isos.count, 1);
		cue_disc_t *tmp_disc = (cue_disc_t *)malloc(sizeof(*tmp_disc));
		if (!iso_owned || !tmp_disc) {
			free(iso_owned);
			free(tmp_disc);
			rc = -1;
		} else {
			for (size_t c = 0; c < local_cues.count; c++) {
				char dummy_err[128];
				if (cue_parse(local_cues.paths[c], tmp_disc, dummy_err, sizeof(dummy_err)) == 0) {
					for (int f = 0; f < tmp_disc->num_files; f++) {
						for (size_t k = 0; k < local_isos.count; k++) {
							if (same_file_path(tmp_disc->files[f].path, local_isos.paths[k])) {
								iso_owned[k] = 1;
							}
						}
					}
				}
			}
			for (size_t k = 0; k < local_isos.count; k++) {
				if (!iso_owned[k]) {
					if (cue_list_push(list, local_isos.paths[k]) != 0) { rc = -1; break; }
				}
			}
			free(tmp_disc);
			free(iso_owned);
		}
	}

	cue_list_free(&local_cues);
	cue_list_free(&local_isos);
	return rc;
}

int cue_scan_dir(const char *root_dir, int recursive, cue_list_t *list) {
	memset(list, 0, sizeof(*list));

	struct stat st;
	if (lstat(root_dir, &st) != 0) return -1;
	if (S_ISREG(st.st_mode)) {
		if (ends_with_ci(root_dir, ".cue") || ends_with_ci(root_dir, ".iso")) {
			return cue_list_push(list, root_dir);
		}
		return -1;
	}
	if (!S_ISDIR(st.st_mode) && stat(root_dir, &st) != 0) return -1;
	if (!S_ISDIR(st.st_mode)) return -1;

	// Trim trailing slash (except "/")
	char clean[CUE_PATH_MAX];
	int cn = snprintf(clean, sizeof(clean), "%s", root_dir);
	if (cn < 0 || (size_t)cn >= sizeof(clean)) return -1;
	size_t l = strlen(clean);
	while (l > 1 && clean[l - 1] == '/') clean[--l] = '\0';

	if (scan_walk(clean, recursive, 0, list) != 0) return -1;
	if (list->count > 1) {
		qsort(list->paths, list->count, sizeof(char *), cmp_strptr);
	}
	return 0;
}

void cue_list_free(cue_list_t *list) {
	if (!list) return;
	for (size_t i = 0; i < list->count; i++) free(list->paths[i]);
	free(list->paths);
	memset(list, 0, sizeof(*list));
}
