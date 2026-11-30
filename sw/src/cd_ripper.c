#define _GNU_SOURCE
#include "cd_ripper.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/cdrom.h>
#include <scsi/sg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int is_valid_device_path(const char *path) {
	if (!path || strncmp(path, "/dev/", 5) != 0) return 0;
	if (strstr(path, "..") != NULL) return 0;
	return 1;
}

static int eject_via_execv(const char *path) {
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO) close(devnull);
		}
		char *const argv[] = { (char *)"/usr/bin/eject", (char *)"--", (char *)path, NULL };
		execv("/usr/bin/eject", argv);
		_exit(127);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) return -1;
	}
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static const uint8_t s_cd_sync[12] = {
	0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
};

// Request maximum optical spindle speed via SCSI MMC SET CD SPEED (0xBB, 0xFFFF).
// Prevents LG/Hitachi slimline drives (e.g. HL-DT-ST GUD1N) from staying throttled
// at 4x-7x quiet/riplock speed on CDDA audio tracks or after a single sector retry.
static void sg_set_max_speed(int fd) {
	uint8_t cdb[12] = { 0xBB, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0 };
	uint8_t sense[32];
	memset(sense, 0, sizeof(sense));
	sg_io_hdr_t io;
	memset(&io, 0, sizeof(io));
	io.interface_id    = 'S';
	io.dxfer_direction = SG_DXFER_NONE;
	io.cmd_len         = sizeof(cdb);
	io.mx_sb_len       = sizeof(sense);
	io.cmdp            = cdb;
	io.sbp             = sense;
	io.timeout         = 5000;
	(void)ioctl(fd, SG_IO, &io);
}

// Low-level SCSI MMC READ CD (opcode 0xBE) for `count` raw 2352-byte sectors at `lba`.
// Expected Sector Type = 0x00 (Any Type), Main Channel = 0xF8 (Sync+Hdr+Subhdr+User+EDC/ECC).
static int sg_read_cd_raw(int fd, uint32_t lba, uint32_t count, uint8_t *buf,
                          uint8_t *sense_key_out, uint8_t *asc_out) {
	uint8_t cdb[12];
	memset(cdb, 0, sizeof(cdb));
	cdb[0] = 0xBE; // READ CD
	cdb[1] = 0x00; // Expected Sector Type: Any (works across Mode1, Mode2/XA, and Audio)
	cdb[2] = (uint8_t)((lba >> 24) & 0xFFU);
	cdb[3] = (uint8_t)((lba >> 16) & 0xFFU);
	cdb[4] = (uint8_t)((lba >>  8) & 0xFFU);
	cdb[5] = (uint8_t)((lba >>  0) & 0xFFU);
	cdb[6] = (uint8_t)((count >> 16) & 0xFFU);
	cdb[7] = (uint8_t)((count >>  8) & 0xFFU);
	cdb[8] = (uint8_t)((count >>  0) & 0xFFU);
	cdb[9] = 0xF8; // Sync + All Headers + User Data + EDC/ECC (2352 bytes/sector)
	cdb[10] = 0x00; // Sub-channel: None
	cdb[11] = 0x00;

	uint8_t sense[32];
	memset(sense, 0, sizeof(sense));

	sg_io_hdr_t io;
	memset(&io, 0, sizeof(io));
	io.interface_id    = 'S';
	io.dxfer_direction = SG_DXFER_FROM_DEV;
	io.cmd_len         = sizeof(cdb);
	io.mx_sb_len       = sizeof(sense);
	io.dxfer_len       = count * 2352U;
	io.dxferp          = buf;
	io.cmdp            = cdb;
	io.sbp             = sense;
	io.timeout         = 30000; // 30s timeout for spin-up / retries

	if (ioctl(fd, SG_IO, &io) < 0) {
		return -1;
	}

	if ((io.info & SG_INFO_OK_MASK) != SG_INFO_OK) {
		if (sense_key_out) *sense_key_out = (io.sb_len_wr >= 3) ? (sense[2] & 0x0FU) : 0;
		if (asc_out)       *asc_out       = (io.sb_len_wr >= 13) ? sense[12] : 0;
		return -2;
	}
	return 0;
}

int cd_drive_read_raw(cd_drive_t *drv, uint32_t lba, uint32_t count,
                      uint8_t *buf, int allow_gap_blank,
                      char *errbuf, size_t errlen) {
	if (!drv || drv->fd < 0 || count == 0) return -1;

	uint8_t sk = 0, asc = 0;
	if (sg_read_cd_raw(drv->fd, lba, count, buf, &sk, &asc) == 0) {
		return 0;
	}

	// Burst failed: retry sector-by-sector so a single transition/scratched sector
	// doesn't sink a whole 16-sector read.
	for (uint32_t i = 0; i < count; i++) {
		uint32_t cur_lba = lba + i;
		uint8_t *dst = buf + (size_t)i * 2352U;
		int ok = 0;
		int max_tries = allow_gap_blank ? 2 : 5;
		for (int attempt = 0; attempt < max_tries; attempt++) {
			if (sg_read_cd_raw(drv->fd, cur_lba, 1, dst, &sk, &asc) == 0) {
				ok = 1;
				if (attempt > 0) drv->recovered_sectors++;
				break;
			}
			usleep(50000);
		}
		if (!ok) {
			if (allow_gap_blank) {
				memset(dst, 0, 2352U);
				drv->blanked_gap_sectors++;
			} else {
				if (errbuf && errlen > 0) {
					snprintf(errbuf, errlen,
					         "Optical read error at LBA %u (sense=0x%02X, ASC=0x%02X)",
					         cur_lba, sk, asc);
				}
				return -1;
			}
		}
	}
	// Ask drive to ramp back up to max speed after recovering from a retry burst
	sg_set_max_speed(drv->fd);
	return 0;
}

int cd_drive_open(cd_drive_t *drv, const char *dev_path, char *errbuf, size_t errlen) {
	memset(drv, 0, sizeof(*drv));
	drv->fd = -1;

	const char *path = (dev_path && dev_path[0]) ? dev_path : "/dev/sr0";
	if (!is_valid_device_path(path)) {
		snprintf(errbuf, errlen, "Invalid optical device path '%s' (must be under /dev/)", path);
		return -1;
	}
	int n = snprintf(drv->dev_path, sizeof(drv->dev_path), "%s", path);
	if (n < 0 || (size_t)n >= sizeof(drv->dev_path)) {
		snprintf(errbuf, errlen, "Optical device path too long");
		return -1;
	}

	drv->fd = open(path, O_RDONLY | O_NONBLOCK);
	if (drv->fd < 0) {
		snprintf(errbuf, errlen, "Cannot open optical drive '%s': %s", path, strerror(errno));
		return -1;
	}
	struct stat st;
	if (fstat(drv->fd, &st) != 0 || (!S_ISBLK(st.st_mode) && !S_ISCHR(st.st_mode))) {
		snprintf(errbuf, errlen, "Path '%s' is not a block or character device", path);
		cd_drive_close(drv);
		return -1;
	}

	// Wait up to ~6 seconds if drive is still spinning up after disc insertion
	int status = CDS_NO_INFO;
	for (int tries = 0; tries < 24; tries++) {
		status = ioctl(drv->fd, CDROM_DRIVE_STATUS, CDSL_CURRENT);
		if (status == CDS_DISC_OK) break;
		if (status == CDS_DRIVE_NOT_READY) {
			usleep(250000);
			continue;
		}
		break;
	}

	if (status == CDS_NO_DISC) {
		snprintf(errbuf, errlen, "No disc detected in '%s'", path);
		cd_drive_close(drv);
		return -1;
	} else if (status == CDS_TRAY_OPEN) {
		snprintf(errbuf, errlen, "Optical drive tray is open ('%s')", path);
		cd_drive_close(drv);
		return -1;
	} else if (status != CDS_DISC_OK && status != CDS_NO_INFO) {
		snprintf(errbuf, errlen, "Optical drive '%s' not ready (status=%d)", path, status);
		cd_drive_close(drv);
		return -1;
	}

	// Read TOC header
	struct cdrom_tochdr tochdr;
	if (ioctl(drv->fd, CDROMREADTOCHDR, &tochdr) < 0) {
		snprintf(errbuf, errlen, "Failed reading CD TOC from '%s': %s", path, strerror(errno));
		cd_drive_close(drv);
		return -1;
	}

	int ntracks = (int)tochdr.cdth_trk1 - (int)tochdr.cdth_trk0 + 1;
	if (ntracks <= 0 || ntracks > CUE_MAX_TRACKS) {
		snprintf(errbuf, errlen, "Invalid CD TOC track range (%u..%u)",
		         tochdr.cdth_trk0, tochdr.cdth_trk1);
		cd_drive_close(drv);
		return -1;
	}

	drv->num_tracks = ntracks;
	for (int i = 0; i < ntracks; i++) {
		struct cdrom_tocentry ent;
		memset(&ent, 0, sizeof(ent));
		ent.cdte_track  = (uint8_t)(tochdr.cdth_trk0 + i);
		ent.cdte_format = CDROM_LBA;
		if (ioctl(drv->fd, CDROMREADTOCENTRY, &ent) < 0) {
			snprintf(errbuf, errlen, "Failed reading TOC entry for track %d: %s",
			         i + 1, strerror(errno));
			cd_drive_close(drv);
			return -1;
		}
		drv->track_start_lba[i] = (uint32_t)ent.cdte_addr.lba;
		drv->track_ctrl[i]      = ent.cdte_ctrl;
		drv->track_pregap[i]    = 0;
	}

	// Lead-out entry gives total disc end LBA
	struct cdrom_tocentry leadout;
	memset(&leadout, 0, sizeof(leadout));
	leadout.cdte_track  = CDROM_LEADOUT;
	leadout.cdte_format = CDROM_LBA;
	if (ioctl(drv->fd, CDROMREADTOCENTRY, &leadout) < 0) {
		snprintf(errbuf, errlen, "Failed reading CD lead-out TOC entry: %s", strerror(errno));
		cd_drive_close(drv);
		return -1;
	}
	drv->leadout_lba = (uint32_t)leadout.cdte_addr.lba;

	// Compute raw track frame spans & detect exact Mode 1 / Mode 2 / Audio types
	uint8_t probe_sec[2352];
	for (int i = 0; i < ntracks; i++) {
		uint32_t next_lba = (i + 1 < ntracks) ? drv->track_start_lba[i + 1] : drv->leadout_lba;
		if (next_lba < drv->track_start_lba[i]) {
			snprintf(errbuf, errlen, "Malformed TOC: track %d end < start", i + 1);
			cd_drive_close(drv);
			return -1;
		}
		drv->track_frames[i] = next_lba - drv->track_start_lba[i];

		if ((drv->track_ctrl[i] & CDROM_DATA_TRACK) != 0) {
			// Probe first sector of data track to distinguish MODE1_RAW vs MODE2_RAW
			uint8_t sk = 0, asc = 0;
			if (sg_read_cd_raw(drv->fd, drv->track_start_lba[i], 1, probe_sec, &sk, &asc) == 0 &&
			    memcmp(probe_sec, s_cd_sync, 12) == 0) {
				drv->track_type[i] = (probe_sec[15] == 0x02) ? TRACK_MODE2_2352 : TRACK_MODE1_2352;
			} else {
				drv->track_type[i] = TRACK_MODE1_2352;
			}
		} else {
			drv->track_type[i] = TRACK_AUDIO;
		}
	}

	// Mixed-mode pregap detection (Redump/PSX/Saturn/MegaCD convention):
	// When a Data track is followed by an Audio track, the 150 sectors (2s) immediately
	// preceding the Audio track's INDEX 01 are typically Audio INDEX 00 pregap.
	// Probe sector (next_start - 150): if it lacks CD data sync, assign those 150 sectors
	// to the Audio track's pregap so Track 1 stays pure data and CDDA timing is exact!
	for (int i = 0; i + 1 < ntracks; i++) {
		if (drv->track_type[i] != TRACK_AUDIO &&
		    drv->track_type[i + 1] == TRACK_AUDIO &&
		    drv->track_frames[i] > 300U) {
			uint32_t split_lba = drv->track_start_lba[i + 1] - 150U;
			uint8_t sk = 0, asc = 0;
			int is_data_sec = 0;
			if (sg_read_cd_raw(drv->fd, split_lba, 1, probe_sec, &sk, &asc) == 0 &&
			    memcmp(probe_sec, s_cd_sync, 12) == 0) {
				is_data_sec = 1;
			}
			if (!is_data_sec) {
				drv->track_frames[i]      -= 150U;
				drv->track_start_lba[i + 1] = split_lba;
				drv->track_frames[i + 1]  += 150U;
				drv->track_pregap[i + 1]   = 150U;
			}
		}
	}

	// Request full 24x CAV optical read speed (especially important for CDDA tracks!)
	sg_set_max_speed(drv->fd);

	return 0;
}

void cd_drive_close(cd_drive_t *drv) {
	if (drv && drv->fd >= 0) {
		close(drv->fd);
		drv->fd = -1;
	}
}

int cd_drive_eject(const char *dev_path) {
	const char *path = (dev_path && dev_path[0]) ? dev_path : "/dev/sr0";
	if (!is_valid_device_path(path)) return -1;
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) != 0 || (!S_ISBLK(st.st_mode) && !S_ISCHR(st.st_mode))) {
		close(fd);
		return -1;
	}

	// 1. Explicitly unlock tray (Linux /proc/sys/dev/cdrom/lock defaults to 1)
	(void)ioctl(fd, CDROM_LOCKDOOR, 0);

	// 2. Standard Linux CD-ROM eject ioctl
	if (ioctl(fd, CDROMEJECT, 0) == 0) {
		close(fd);
		return 0;
	}

	// 3. Direct SCSI SG_IO fallback for USB-SATA optical drives (e.g. HL-DT-ST GUD1N):
	//    PREVENT/ALLOW MEDIUM REMOVAL (0x1E, allow=0) + START STOP UNIT (0x1B, LoEj=1)
	uint8_t sense[32];
	sg_io_hdr_t io;

	uint8_t allow_cdb[6] = { 0x1E, 0x00, 0x00, 0x00, 0x00, 0x00 };
	memset(sense, 0, sizeof(sense));
	memset(&io, 0, sizeof(io));
	io.interface_id    = 'S';
	io.dxfer_direction = SG_DXFER_NONE;
	io.cmd_len         = sizeof(allow_cdb);
	io.mx_sb_len       = sizeof(sense);
	io.cmdp            = allow_cdb;
	io.sbp             = sense;
	io.timeout         = 5000;
	(void)ioctl(fd, SG_IO, &io);

	uint8_t eject_cdb[6] = { 0x1B, 0x00, 0x00, 0x00, 0x02, 0x00 }; // LoEj=1, Start=0
	memset(sense, 0, sizeof(sense));
	memset(&io, 0, sizeof(io));
	io.interface_id    = 'S';
	io.dxfer_direction = SG_DXFER_NONE;
	io.cmd_len         = sizeof(eject_cdb);
	io.mx_sb_len       = sizeof(sense);
	io.cmdp            = eject_cdb;
	io.sbp             = sense;
	io.timeout         = 10000;
	int sgr = ioctl(fd, SG_IO, &io);
	close(fd);
	if (sgr == 0 && (io.info & SG_INFO_OK_MASK) == SG_INFO_OK) {
		return 0;
	}

	// 4. Final fallback: BusyBox /usr/bin/eject (fork+execv, no shell)
	return eject_via_execv(path);
}

void cd_drive_to_cue_disc(const cd_drive_t *drv,
                          const char *out_dir,
                          const char *disc_name,
                          cue_disc_t *disc_out) {
	memset(disc_out, 0, sizeof(*disc_out));
	snprintf(disc_out->cue_path, sizeof(disc_out->cue_path), "%s", drv->dev_path);
	snprintf(disc_out->base_dir, sizeof(disc_out->base_dir), "%s", out_dir);
	snprintf(disc_out->disc_name, sizeof(disc_out->disc_name), "%s", disc_name);

	disc_out->num_files = 1;
	snprintf(disc_out->files[0].path, sizeof(disc_out->files[0].path), "%s", drv->dev_path);
	disc_out->files[0].size_bytes = (uint64_t)drv->leadout_lba * 2352ULL;
	disc_out->total_source_bytes  = disc_out->files[0].size_bytes;

	disc_out->num_tracks = drv->num_tracks;
	uint32_t chd_cursor = 0;
	for (int i = 0; i < drv->num_tracks; i++) {
		cue_track_t *tr = &disc_out->tracks[i];
		tr->track_num         = i + 1;
		tr->type              = drv->track_type[i];
		tr->file_index        = 0;
		tr->file_offset_bytes = (uint64_t)drv->track_start_lba[i] * 2352ULL;
		tr->pregap_frames     = drv->track_pregap[i];
		tr->sector_size       = 2352U;
		tr->frames            = drv->track_frames[i];
		uint32_t rem          = tr->frames % 4U;
		tr->pad_frames        = (rem == 0U) ? 0U : (4U - rem);
		tr->chd_start_frame   = chd_cursor;
		chd_cursor           += tr->frames + tr->pad_frames;
	}
	disc_out->total_frames = chd_cursor;
}
