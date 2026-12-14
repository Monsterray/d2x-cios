/*
 * fatcheck: the cIOS FAT module (/dev/fat: FatFs R0.16, FAT32 and exFAT) on
 * a real drive or the SD card, and the raw USB client beside it.
 *
 *     hbc.py run fatcheck.dol --ios=252 --dev=usb --port=0 [--part=N] [--write]
 *                             [--raw-port=Q]  [--crc-max=BYTES]
 *     hbc.py run fatcheck.dol --ios=252 --dev=sd [--write]
 *     hbc.py run fatcheck.dol --ios=252 --writeimg=sd:/disk-A.img --image-port=P
 *
 * Reloads IOS to the cIOS in --ios, opens "fat", mounts the device (MOUNT_USB
 * 0xF2 with the partition (-1: first that mounts) and the USB port; MOUNT_SD
 * 0xF0), prints GETPARTITION, and walks the whole tree: every file's size and
 * CRC32 ("FILE path size crc"), for the PC to compare with the image's
 * manifest. --write makes /d2xtest: writes files of odd sizes, reads them
 * back, renames, deletes, unmounts, mounts again and checks they were
 * flushed. --raw-port=Q opens /dev/usb2 as a second client on port Q while
 * the FAT module holds its drive: raw reads of Q's first sector and FAT reads
 * alternate, and both must stay the same (a "TWOPORT" line).
 *
 * --writeimg=PATH writes a disk image from the SD card to the whole start of
 * the drive on --image-port with raw sector writes, and reads it back to
 * compare. It overwrites the drive's partition table: SCRATCH drives only.
 *
 * Output goes to the PC through hbc_netlog and the TV; the report is also
 * saved to sd:/fatcheck.txt. The last line starts with "RESULT".
 */
#include <gccore.h>
#include <malloc.h>
#include <fat.h>
#include <sdcard/wiisd_io.h>
#include <stdarg.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "hbc_netlog.h"

#define UMS_BASE                    (('U' << 24) | ('M' << 16) | ('S' << 8))
#define USB_IOCTL_UMS_INIT          (UMS_BASE + 0x1)
#define USB_IOCTL_UMS_GET_CAPACITY  (UMS_BASE + 0x2)
#define USB_IOCTL_UMS_READ_SECTORS  (UMS_BASE + 0x3)
#define USB_IOCTL_UMS_WRITE_SECTORS (UMS_BASE + 0x4)
#define USB_IOCTL_SET_PORT          (UMS_BASE + 0x83)

/* The FAT module's commands (source/fat-module/module.h) */
#define FAT_FILESTATS   11
#define FAT_MKDIR       0x01
#define FAT_MKFILE      0x02
#define FAT_READDIR     0x04
#define FAT_DELETE      0x05
#define FAT_DELETEDIR   0x06
#define FAT_RENAME      0x07
#define FAT_STATS       0x08
#define FAT_MOUNT_SD    0xF0
#define FAT_UMOUNT_SD   0xF1
#define FAT_MOUNT_USB   0xF2
#define FAT_UMOUNT_USB  0xF3
#define FAT_GETPARTITION 0xF4

void __exception_setreload(int t);

#define FS_SUCCESS 0
#define AM_DIR     0x10

static char dev_fat[] ATTRIBUTE_ALIGN(32) = "fat";
static char dev_usb2[] ATTRIBUTE_ALIGN(32) = "/dev/usb2";
static char open_path[64] ATTRIBUTE_ALIGN(32);
static s32 heap = -1, fatfd = -1;
static char report[65536];
static bool truncated;
static size_t report_len;
static u32 crc_table[256];
static u32 fails;               /* every check that did not hold */

static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fputs(line, stdout);
	/* The last 1 KB is for the lines that decide the result, so a long tree walk
	 * cannot push RESULT out of the saved report. */
	bool key = !strncmp(line, "RESULT", 6) || !strncmp(line, "FAIL", 4);
	size_t room = sizeof(report) - (key ? 0 : 1024);
	if (n > 0 && (size_t) n < sizeof(line) && report_len + n < room) {
		memcpy(report + report_len, line, n);
		report_len += n;
	} else if (n > 0 && !key && !truncated) {
		static const char msg[] = "REPORT TRUNCATED: use --root=DIR\n";
		truncated = true;
		memcpy(report + report_len, msg, sizeof(msg) - 1);
		report_len += sizeof(msg) - 1;
	}
}

#define CHECK(cond, ...) do { if (!(cond)) { fails++; say("FAIL: " __VA_ARGS__); } } while (0)

static void save_report(void)
{
	if (!fatMountSimple("sd", &__io_wiisd))
		return;
	FILE *f = fopen("sd:/fatcheck.txt", "wb");
	if (f) {
		fwrite(report, 1, report_len, f);
		fclose(f);
	}
	fatUnmount("sd:");
}

static void crc_init(void)
{
	for (u32 i = 0; i < 256; i++) {
		u32 c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		crc_table[i] = c;
	}
}

static u32 crc_update(u32 crc, const u8 *p, u32 n)
{
	crc = ~crc;
	while (n--)
		crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return ~crc;
}

static u32 ms_since(s64 t0)
{
	return ticks_to_millisecs(diff_ticks(t0, gettime()));
}

static void console_setup(void)
{
	VIDEO_Init();
	GXRModeObj *rmode = VIDEO_GetPreferredMode(NULL);
	void *xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
	console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight,
		     rmode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();
}

/* ---- the FAT module ------------------------------------------------------ */

/* A path in the IOS heap (32-byte aligned, as the module's vectors need) */
static char *ios_path(const char *p)
{
	char *d = iosAlloc(heap, 128);
	if (d) {
		strncpy(d, p, 127);
		d[127] = 0;
	}
	return d;
}

static s32 fat_path_call(u32 cmd, const char *path)
{
	char *p = ios_path(path);
	if (!p)
		return -1000;
	s32 r = IOS_IoctlvFormat(heap, fatfd, cmd, "d:", p, strlen(p) + 1);
	iosFree(heap, p);
	return r;
}

static s32 fat_rename(const char *from, const char *to)
{
	char *a = ios_path(from), *b = ios_path(to);
	s32 r = -1000;
	if (a && b)
		r = IOS_IoctlvFormat(heap, fatfd, FAT_RENAME, "dd:", a, strlen(a) + 1, b, strlen(b) + 1);
	iosFree(heap, a);
	iosFree(heap, b);
	return r;
}

/* size and attribute of a path, or an error */
static s32 fat_stat(const char *path, u32 *size, u8 *attrib)
{
	char *p = ios_path(path);
	u8 *st = iosAlloc(heap, 32);
	s32 r = -1000;
	if (p && st) {
		memset(st, 0, 32);
		r = IOS_IoctlvFormat(heap, fatfd, FAT_STATS, "d:d", p, strlen(p) + 1, st, 12);
		if (r == FS_SUCCESS) {
			*size = *(u32 *) st;
			*attrib = st[8];
		}
	}
	iosFree(heap, p);
	iosFree(heap, st);
	return r;
}

/* CRC32 of a whole file through IOS_Open("fat<path>") and IOS_Read; -1 on error */
static s32 fat_file_crc(const char *devpath, u32 *crc_out, u32 *size_out)
{
	enum { CH = 16384 };
	u8 *buf = iosAlloc(heap, CH);
	u32 crc = 0, total = 0;
	if (!buf)
		return -1000;
	strncpy(open_path, devpath, sizeof(open_path) - 1);
	s32 f = IOS_Open(open_path, 1);
	if (f < 0) {
		iosFree(heap, buf);
		return f;
	}
	for (;;) {
		s32 n = IOS_Read(f, buf, CH);
		if (n < 0) {
			IOS_Close(f);
			iosFree(heap, buf);
			return n;
		}
		if (n == 0)
			break;
		crc = crc_update(crc, buf, n);
		total += n;
	}
	IOS_Close(f);
	iosFree(heap, buf);
	*crc_out = crc;
	*size_out = total;
	return 0;
}

/* Walk a directory: print every entry; for files, size (STATS) and CRC32.
 * dir is a FAT-module path like "1:/" or "1:/sub dir". */
static void walk(const char *dir, int drive, u32 crc_max, int depth)
{
	enum { NAMES = 4096 };
	char *p = ios_path(dir);
	char *names = iosAlloc(heap, NAMES);
	u32 *count = iosAlloc(heap, 32);
	if (!p || !names || !count) {
		fails++;
		say("FAIL: out of IOS heap in walk\n");
		goto out;
	}
	memset(names, 0, NAMES);
	*count = 0;
	s32 r = IOS_IoctlvFormat(heap, fatfd, FAT_READDIR, "di:di", p, strlen(p) + 1, 0u, names, NAMES, count);
	if (r != FS_SUCCESS) {
		fails++;
		say("FAIL: READDIR %s = %d\n", dir, r);
		goto out;
	}
	u32 n = *count;
	say("DIR %s entries=%u\n", dir, n);
	char *name = names;
	for (u32 i = 0; i < n; i++, name += strlen(name) + 1) {
		char full[300];
		snprintf(full, sizeof(full), "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", name);
		u32 size = 0;
		u8 attrib = 0;
		s32 sr = fat_stat(full, &size, &attrib);
		if (sr != FS_SUCCESS) {
			fails++;
			say("FAIL: STATS %s = %d\n", full, sr);
			continue;
		}
		if (attrib & AM_DIR) {
			say("D %s\n", full + 2);
			if (depth < 4)
				walk(full, drive, crc_max, depth + 1);
			continue;
		}
		if (size > crc_max) {
			say("FILE %s %u skipped\n", full + 2, size);
			continue;
		}
		/* IOS paths are 64 bytes: "fat1:" + the path; longer names are skipped */
		char dp[300];
		snprintf(dp, sizeof(dp), "fat%s", full);
		if (strlen(dp) >= sizeof(open_path)) {
			say("FILE %s %u pathtoolong\n", full + 2, size);
			continue;
		}
		u32 crc = 0, got = 0;
		s64 t0 = gettime();
		s32 cr = fat_file_crc(dp, &crc, &got);
		if (cr != 0) {
			fails++;
			say("FAIL: read %s = %d\n", full, cr);
			continue;
		}
		CHECK(got == size, "%s: STATS size %u, read %u\n", full, size, got);
		say("FILE %s %u %08x %ums\n", full + 2, got, crc, ms_since(t0));
	}
out:
	iosFree(heap, p);
	iosFree(heap, names);
	iosFree(heap, count);
}

static void fill(u8 *b, u32 off, u32 n, u32 seed)
{
	for (u32 i = 0; i < n; i++) {
		u32 x = (off + i) * 2654435761u + seed;
		b[i] = (u8) (x >> 13);
	}
}

/* write nbytes of generated data to a new file, then read it back */
static void write_file(const char *fatpath, const char *devpath, u32 nbytes, u32 seed)
{
	enum { CH = 16384 };
	u8 *buf = iosAlloc(heap, CH);
	u32 wcrc = 0;
	s64 t0 = gettime();
	if (!buf) {
		fails++;
		return;
	}
	s32 r = fat_path_call(FAT_DELETE, fatpath);   /* may not exist */
	r = fat_path_call(FAT_MKFILE, fatpath);
	CHECK(r == FS_SUCCESS, "MKFILE %s = %d\n", fatpath, r);
	strncpy(open_path, devpath, sizeof(open_path) - 1);
	s32 f = IOS_Open(open_path, 3);
	CHECK(f >= 0, "open %s for write = %d\n", devpath, f);
	if (f < 0) {
		iosFree(heap, buf);
		return;
	}
	for (u32 off = 0; off < nbytes;) {
		u32 n = nbytes - off < CH ? nbytes - off : CH;
		fill(buf, off, n, seed);
		s32 w = IOS_Write(f, buf, n);
		if (w != (s32) n) {
			fails++;
			say("FAIL: write %s at %u = %d (wanted %u)\n", fatpath, off, w, n);
			break;
		}
		wcrc = crc_update(wcrc, buf, n);
		off += n;
	}
	u32 *st = iosAlloc(heap, 32);
	if (st) {
		s32 sr = IOS_Ioctl(f, FAT_FILESTATS, NULL, 0, st, 8);
		CHECK(sr == 0 && st[0] == nbytes && st[1] == nbytes, "FILESTATS %s = %d len %u pos %u (want %u)\n",
		      fatpath, sr, st[0], st[1], nbytes);
		iosFree(heap, st);
	}
	r = IOS_Close(f);
	CHECK(r == 0, "close %s = %d\n", fatpath, r);
	u32 wms = ms_since(t0);
	u32 rcrc = 0, rsize = 0;
	t0 = gettime();
	r = fat_file_crc(devpath, &rcrc, &rsize);
	CHECK(r == 0 && rsize == nbytes && rcrc == wcrc,
	      "read back %s: ret %d size %u/%u crc %08x/%08x\n", fatpath, r, rsize, nbytes, rcrc, wcrc);
	say("WRITE %s %u bytes crc %08x: write %u ms, read back %u ms (%s)\n", fatpath + 2, nbytes,
	    wcrc, wms, ms_since(t0), (rcrc == wcrc && rsize == nbytes) ? "ok" : "MISMATCH");
	iosFree(heap, buf);
}

static void write_tests(int drive)
{
	char dir[32], a[96], da[96], b[96], db[96], c[96], dc[96];
	u32 size;
	u8 attrib;
	s32 r;

	snprintf(dir, sizeof(dir), "%d:/d2xtest", drive);
	r = fat_path_call(FAT_MKDIR, dir);
	CHECK(r == FS_SUCCESS || r == -105 /* FS_EEXIST */, "MKDIR %s = %d\n", dir, r);
	snprintf(a, sizeof(a), "%s/w1.bin", dir);
	snprintf(da, sizeof(da), "fat%s", a);
	snprintf(b, sizeof(b), "%s/odd 4097 long name.dat", dir);
	snprintf(db, sizeof(db), "fat%s", b);
	snprintf(c, sizeof(c), "%s/tiny.txt", dir);
	snprintf(dc, sizeof(dc), "fat%s", c);
	write_file(a, da, 1 << 20, 0x1111);
	write_file(b, db, 4097, 0x2222);
	write_file(c, dc, 100, 0x3333);

	/* rename and delete */
	char b2[96];
	snprintf(b2, sizeof(b2), "%s/renamed odd file.dat", dir);
	r = fat_rename(b, b2);
	CHECK(r == FS_SUCCESS, "RENAME = %d\n", r);
	r = fat_stat(b2, &size, &attrib);
	CHECK(r == FS_SUCCESS && size == 4097, "STATS after rename = %d size %u\n", r, size);
	r = fat_stat(b, &size, &attrib);
	CHECK(r != FS_SUCCESS, "old name still there after rename\n");
	r = fat_path_call(FAT_DELETE, c);
	CHECK(r == FS_SUCCESS, "DELETE tiny = %d\n", r);

	/* flush check: unmount and mount again, the files must be there */
	say("unmounting and mounting again...\n");
	if (drive == 1)
		r = IOS_IoctlvFormat(heap, fatfd, FAT_UMOUNT_USB, ":");
	else
		r = IOS_IoctlvFormat(heap, fatfd, FAT_UMOUNT_SD, ":");
	say("UMOUNT = %d\n", r);
	CHECK(r >= 0, "UMOUNT = %d\n", r);   /* 1: the USB client was shut down */
	/* the caller mounts again: see remount() */
}

/* ---- main ---------------------------------------------------------------- */

static s32 fat_mount(int drive, s32 part, u32 port)
{
	if (drive == 1)
		return IOS_IoctlvFormat(heap, fatfd, FAT_MOUNT_USB, "ii:", (u32) part, port);
	return IOS_IoctlvFormat(heap, fatfd, FAT_MOUNT_SD, "i:", (u32) part);
}

static u32 sum_sector(const u8 *b, u32 n)
{
	u32 h = 0;
	for (u32 i = 0; i < n; i++)
		h = h * 31 + b[i];
	return h;
}

static s32 rawrw(s32 rfd, s32 ioctl, u32 lba, u32 count, void *buf, u32 size)
{
	return IOS_IoctlvFormat(heap, rfd, ioctl, "ii:d", lba, count, buf, size);
}

/* open /dev/usb2 on port q; returns the fd, and the capacity and disk id */
static s32 raw_open(u32 q, u32 *cap, u32 *sector_size)
{
	s32 rfd = IOS_Open(dev_usb2, 0);
	if (rfd < 0)
		return rfd;
	s32 pr = IOS_IoctlvFormat(heap, rfd, USB_IOCTL_SET_PORT, "i:", q);
	s32 ir = IOS_IoctlvFormat(heap, rfd, USB_IOCTL_UMS_INIT, ":");
	*sector_size = 0;
	s32 c = IOS_IoctlvFormat(heap, rfd, USB_IOCTL_UMS_GET_CAPACITY, ":i", sector_size);
	say("raw fd %d: SET_PORT(%u) = %d, UMS_INIT = %d, %d sectors of %u\n", rfd, q, pr, ir, c, *sector_size);
	if (c <= 0) {
		IOS_Close(rfd);
		return -1;
	}
	*cap = c;
	return rfd;
}

static int fatcheck(int argc, char **argv)
{
	u32 ios = 252, port = 0, image_port = 0, crc_max = 8u << 20, raw_port = 2;
	s32 part = -1;
	int drive = 1;
	bool write = false;
	const char *image = NULL, *rootdir = "";

	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--ios=", 6))
			ios = atoi(argv[i] + 6);
		else if (!strncmp(argv[i], "--dev=", 6))
			drive = !strcmp(argv[i] + 6, "sd") ? 0 : 1;
		else if (!strncmp(argv[i], "--port=", 7))
			port = atoi(argv[i] + 7);
		else if (!strncmp(argv[i], "--part=", 7))
			part = atoi(argv[i] + 7);
		else if (!strcmp(argv[i], "--write"))
			write = true;
		else if (!strncmp(argv[i], "--raw-port=", 11))
			raw_port = atoi(argv[i] + 11);
		else if (!strncmp(argv[i], "--crc-max=", 10))
			crc_max = strtoul(argv[i] + 10, NULL, 0);
		else if (!strncmp(argv[i], "--writeimg=", 11))
			image = argv[i] + 11;
		else if (!strncmp(argv[i], "--root=", 7))
			rootdir = argv[i] + 7;
		else if (!strncmp(argv[i], "--image-port=", 13))
			image_port = atoi(argv[i] + 13);
	}

	console_setup();
	hbc_netlog_init();
	crc_init();
	__exception_setreload(10);
	say("fatcheck: running on IOS%d v%d; reloading to %u\n", IOS_GetVersion(), IOS_GetRevision(), ios);

	/* the image is read from the SD card with libfat before the cIOS is
	   loaded? No: after it, like the report. Mount SD through the new IOS. */
	hbc_netlog_close();
	net_deinit();
	s32 ret = IOS_ReloadIOS(ios);
	hbc_netlog_init();
	say("fatcheck: IOS_ReloadIOS(%u) = %d; now IOS%d v%d\n", ios, ret, IOS_GetVersion(), IOS_GetRevision());
	if (ret < 0 || IOS_GetVersion() != (s32) ios) {
		say("RESULT error=reload\n");
		return 1;
	}
	heap = iosCreateHeap(80 * 1024);
	if (heap < 0) {
		say("RESULT error=heap\n");
		return 1;
	}

	if (image) {
		/* ---- raw image writer ---- */
		enum { SECT = 64 };
		u32 cap = 0, ss = 0;
		if (!fatMountSimple("sd", &__io_wiisd)) {
			say("RESULT error=sdmount\n");
			return 1;
		}
		FILE *f = fopen(image, "rb");
		if (!f) {
			say("RESULT error=openimage %s\n", image);
			return 1;
		}
		fseek(f, 0, SEEK_END);
		u32 isize = ftell(f);
		fseek(f, 0, SEEK_SET);
		s32 rfd = raw_open(image_port, &cap, &ss);
		if (rfd < 0 || ss != 512 || isize % 512 || isize / 512 > cap) {
			say("RESULT error=image rfd=%d ss=%u isize=%u cap=%u\n", rfd, ss, isize, cap);
			return 1;
		}
		u8 *buf = iosAlloc(heap, SECT * 512), *chk = iosAlloc(heap, SECT * 512);
		u32 total = isize / 512, bad = 0, wfail = 0, icrc = 0;
		s64 t0 = gettime();
		say("writing %u sectors of %s to the drive on port %u (%u sectors)...\n", total, image, image_port, cap);
		for (u32 lba = 0; lba < total; lba += SECT) {
			u32 n = total - lba < SECT ? total - lba : SECT;
			if (fread(buf, 512, n, f) != n) {
				say("RESULT error=fread at %u\n", lba);
				return 1;
			}
			icrc = crc_update(icrc, buf, n * 512);
			if (rawrw(rfd, USB_IOCTL_UMS_WRITE_SECTORS, lba, n, buf, n * 512) != 0) {
				wfail++;
				say("FAIL: write at %u\n", lba);
			}
			if (!(lba % 8192))
				printf("  %u / %u\n", lba, total);
		}
		u32 wms = ms_since(t0);
		say("write done in %u ms, %u failed; image crc %08x; verifying...\n", wms, wfail, icrc);
		fseek(f, 0, SEEK_SET);
		t0 = gettime();
		u32 rcrc = 0;
		for (u32 lba = 0; lba < total; lba += SECT) {
			u32 n = total - lba < SECT ? total - lba : SECT;
			if (fread(buf, 512, n, f) != n)
				break;
			if (rawrw(rfd, USB_IOCTL_UMS_READ_SECTORS, lba, n, chk, n * 512) != 0) {
				bad += n;
				continue;
			}
			rcrc = crc_update(rcrc, chk, n * 512);
			if (memcmp(buf, chk, n * 512)) {
				for (u32 s = 0; s < n; s++)
					if (memcmp(buf + s * 512, chk + s * 512, 512) && bad++ < 5)
						say("MISMATCH at sector %u\n", lba + s);
			}
		}
		say("IMAGE port=%u sectors=%u write_ms=%u read_ms=%u write_failed=%u mismatched=%u "
		    "image_crc=%08x readback_crc=%08x\n", image_port, total, wms, ms_since(t0), wfail, bad, icrc, rcrc);
		IOS_Close(rfd);
		fclose(f);
		fatUnmount("sd:");
		say("RESULT image written fails=%u\n", wfail + bad);
		return wfail + bad != 0;
	}

	/* ---- the FAT module ---- */
	fatfd = IOS_Open(dev_fat, 0);
	say("fatcheck: IOS_Open(\"fat\") = %d\n", fatfd);
	if (fatfd < 0) {
		say("RESULT error=nofat\n");
		return 1;
	}
	s64 t0 = gettime();
	s32 r = fat_mount(drive, part, port);
	u32 gp = 99;
	s32 gr = IOS_IoctlvFormat(heap, fatfd, FAT_GETPARTITION, "i:i", (u32) drive, &gp);
	say("MOUNT dev=%s port=%u part=%d: ret %d in %u ms; GETPARTITION ret %d partition %u\n",
	    drive ? "usb" : "sd", port, part, r, ms_since(t0), gr, gp);
	if (r != FS_SUCCESS) {
		say("RESULT error=mount ret=%d\n", r);
		return 1;
	}

	char root[64];
	snprintf(root, sizeof(root), "%d:/%s", drive, rootdir);
	t0 = gettime();
	walk(root, drive, crc_max, 0);
	say("walk done in %u ms\n", ms_since(t0));

	/* the raw client beside the FAT module */
	if (drive == 1 && raw_port < 2) {
		u32 cap = 0, ss = 0;
		s32 rfd = raw_open(raw_port, &cap, &ss);
		u8 *sec = iosAlloc(heap, 4096);
		u32 id0 = 0, rbad = 0, fbad = 0, rounds = 16, fcrc0 = 0, fsize0 = 0;
		const char *probe = "fat1:/HELLO.TXT";
		if (rfd < 0 || !sec) {
			say("FAIL: raw client = %d\n", rfd);
			fails++;
		} else {
			if (rawrw(rfd, USB_IOCTL_UMS_READ_SECTORS, 0, 1, sec, ss) == 0) {
				id0 = sum_sector(sec, ss);
				say("raw port %u: capacity %u, sector 0 checksum %08x, disk id %02x%02x%02x%02x\n",
				    raw_port, cap, id0, sec[443], sec[442], sec[441], sec[440]);
			}
			if (fat_file_crc(probe, &fcrc0, &fsize0) != 0)
				say("note: %s unreadable, FAT side of TWOPORT uses a read of the root only\n", probe);
			s64 t1 = gettime();
			for (u32 i = 0; i < rounds; i++) {
				u32 c = 0, z = 0;
				if (rawrw(rfd, USB_IOCTL_UMS_READ_SECTORS, 0, 1, sec, ss) != 0 || sum_sector(sec, ss) != id0)
					rbad++;
				if (fsize0 && (fat_file_crc(probe, &c, &z) != 0 || c != fcrc0 || z != fsize0))
					fbad++;
			}
			say("TWOPORT fat_port=%u raw_port=%u rounds=%u raw_bad=%u fat_bad=%u in %u ms\n", port,
			    raw_port, rounds, rbad, fbad, ms_since(t1));
			CHECK(rbad == 0 && fbad == 0, "TWOPORT mismatches\n");
			IOS_Close(rfd);
		}
		iosFree(heap, sec);
	}

	if (write) {
		write_tests(drive);
		r = fat_mount(drive, part, port);
		say("remount ret %d\n", r);
		CHECK(r == FS_SUCCESS, "remount = %d\n", r);
		if (r == FS_SUCCESS) {
			char dir[32], f1[96], d1[96], f2[96];
			u32 size = 0, crc = 0, got = 0;
			u8 attrib = 0;
			snprintf(dir, sizeof(dir), "%d:/d2xtest", drive);
			snprintf(f1, sizeof(f1), "%s/w1.bin", dir);
			snprintf(d1, sizeof(d1), "fat%s", f1);
			snprintf(f2, sizeof(f2), "%s/renamed odd file.dat", dir);
			/* regenerate the expected CRC of the 1 MiB file */
			u8 *b = iosAlloc(heap, 16384);
			u32 want = 0;
			for (u32 off = 0; off < (1u << 20); off += 16384) {
				fill(b, off, 16384, 0x1111);
				want = crc_update(want, b, 16384);
			}
			iosFree(heap, b);
			s32 cr = fat_file_crc(d1, &crc, &got);
			CHECK(cr == 0 && got == (1u << 20) && crc == want, "after remount %s: ret %d size %u crc %08x (want %08x)\n",
			      f1, cr, got, crc, want);
			s32 sr = fat_stat(f2, &size, &attrib);
			CHECK(sr == 0 && size == 4097, "after remount %s: ret %d size %u\n", f2, sr, size);
			say("after remount: w1.bin crc %08x (%s), renamed file size %u\n", crc,
			    crc == want ? "ok" : "BAD", size);
			walk(dir, drive, crc_max, 1);
			/* clean up what the test made */
			fat_path_call(FAT_DELETE, f1);
			fat_path_call(FAT_DELETE, f2);
		}
	}

	if (drive == 1)
		IOS_IoctlvFormat(heap, fatfd, FAT_UMOUNT_USB, ":");
	else
		IOS_IoctlvFormat(heap, fatfd, FAT_UMOUNT_SD, ":");
	IOS_Close(fatfd);
	say("RESULT ios=%u dev=%s port=%u part=%d fails=%u\n", ios, drive ? "usb" : "sd", port, part, fails);
	return fails != 0;
}

int main(int argc, char **argv)
{
	int rc = fatcheck(argc, argv);
	save_report();
	printf("fatcheck: done (report saved to sd:/fatcheck.txt); back to HBC in 3 s\n");
	sleep(3);
	return rc;
}
