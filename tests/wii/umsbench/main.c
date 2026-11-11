/*
 * umsbench: time USB mass-storage sector reads and writes through a cIOS.
 *
 *     hbc.py run umsbench.dol [--ios=249] [--write-back [--writes=N]]
 *                             [--big-writes=N] [--timeout=N] [--quirks=N] [--log]
 *                             [--pattern=N]   (SCRATCH drives only: overwrites)
 *                             [--port=N|none] [--alternate [--alt-write=N]] [--seq=MIB]
 *
 * --port=N (0 or 1) sends SET_PORT N on the fd before UMS_INIT: the drive of
 * that USB port (docs/usb-ports.md); --port=none sends no SET_PORT, so the fd
 * gets the module's default port. --alternate then also starts the other
 * port on the same fd and switches between the two ten times, reading the
 * capacity and one sector of each drive; they must stay the same per port.
 * --alt-write=N (SCRATCH drives, needs --alternate) writes N sectors and N/4
 * 64-sector blocks switching the port before each write, and checks that
 * each drive got only its own data (an ALTWRITE line).
 *
 * --seq=MIB times sustained sequential reads, read only: for each request
 * size in SEQ_SIZES (512-byte sectors) it reads MIB MiB in a row, 3 passes,
 * each pass at a new place after the middle of the drive (so the drive's
 * cache does not serve a pass from the one before), and prints the median
 * MiB/s with the range, and a SEQ line per size. The read ioctl takes a u32
 * count, but both modules narrow it to a u16 (USBStorage_Read(), EHCI and
 * USBS), so a request can be at most 65535 sectors; SEQ_SIZES stays far
 * below. EHCI bases split a request into 32 KiB SCSI commands; base 58 sends
 * one READ(10) per request and splits its data phase into 16 KiB transfers.
 *
 * --timeout and --log need an EHCI module built with EHCI_DEBUG_LOG:
 * --timeout sets its sector I/O timeout (usb_timeout units; 1000000 is
 * about 1.05 s), --quirks sets its UMS_QUIRK_* bits before UMS_INIT (1: pad
 * every CBW to 12 bytes), --log prints its Bulk-Only event log after the
 * writes. --big-writes is the number of 64-sector writes (default 5, at
 * most --writes).
 *
 * Prints the cIOS in the slot (its TMD version), reloads to it, opens the
 * EHCI module's /dev/usb2, and times reads of 1 and 64 sectors in the middle
 * of the drive. With --write-back it also times writes that put back the
 * bytes it just read, then reads them again to check nothing changed: the
 * drive's data stays as it was. Output goes to the PC through hbc_netlog
 * until the IOS reload; the whole report is also saved to sd:/umsbench.txt
 * (tests/wii/umsbench.py fetches it). Its last line starts with "RESULT".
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
/* EHCI_DEBUG_LOG builds of the EHCI module only */
#define USB_IOCTL_UMS_DEBUG_LOG     (UMS_BASE + 0x90)
#define USB_IOCTL_UMS_SET_TIMEOUT   (UMS_BASE + 0x91)
#define USB_IOCTL_UMS_SET_QUIRKS    (UMS_BASE + 0x92)

#define RUNS      20
#define BIG       64            /* sectors: the EHCI module's 32 KB transfer */

/* --seq request sizes, in 512-byte sectors; SEQ_MAX is the largest */
static const u32 SEQ_SIZES[] = {8, 64, 128, 256, 512, 1024, 2048};
#define SEQ_N      (sizeof(SEQ_SIZES) / sizeof(SEQ_SIZES[0]))
#define SEQ_MAX    2048
#define SEQ_PASSES 3

static char dev_usb2[] ATTRIBUTE_ALIGN(32) = "/dev/usb2";
static s32 heap = -1, fd = -1;
static char report[16384];
static size_t report_len;

/* printf, and keep a copy for sd:/umsbench.txt */
static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fputs(line, stdout);
	if (n > 0 && (size_t) n < sizeof(line) && report_len + n < sizeof(report)) {
		memcpy(report + report_len, line, n);
		report_len += n;
	}
}

/* The SD card only: the USB drive under test stays untouched. */
static void save_report(void)
{
	if (!fatMountSimple("sd", &__io_wiisd))
		return;
	FILE *f = fopen("sd:/umsbench.txt", "wb");
	if (f) {
		fwrite(report, 1, report_len, f);
		fclose(f);
	}
	fatUnmount("sd:");
}

struct timing {
	u32 n, failed;
	u64 total_us, max_us;
};

static void add(struct timing *t, s64 start, s32 ret)
{
	u64 us = ticks_to_microsecs(diff_ticks(start, gettime()));
	t->n++;
	t->total_us += us;
	if (us > t->max_us)
		t->max_us = us;
	if (ret != 0)
		t->failed++;
}

static u32 avg(const struct timing *t)
{
	return t->n ? (u32) (t->total_us / t->n) : 0;
}

static s32 rw(s32 ioctl, u32 lba, u32 count, void *buf, u32 size)
{
	return IOS_IoctlvFormat(heap, fd, ioctl, "ii:d", lba, count, buf, size);
}

/* The EHCI module's event ring: u32 count, then 12-byte events. */
static void print_log(void)
{
	static u8 raw[4 + 256 * 12] ATTRIBUTE_ALIGN(32);
	s32 n = IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_DEBUG_LOG, ":d", raw, sizeof(raw));
	if (n < 4) {
		say("umsbench: DEBUG_LOG = %d (not an EHCI_DEBUG_LOG build?)\n", n);
		return;
	}
	u32 total, t0 = 0, prev = 0;
	memcpy(&total, raw, 4);
	say("umsbench: event log, %u events in all, last %d:\n", total, (n - 4) / 12);
	for (s32 off = 4; off + 12 <= n; off += 12) {
		u32 ticks;
		s32 ret;
		u16 len;
		memcpy(&ticks, raw + off, 4);
		memcpy(&len, raw + off + 6, 2);
		memcpy(&ret, raw + off + 8, 4);
		if (off == 4)
			t0 = prev = ticks;
		/* Hollywood's timer: about 1898 ticks per ms; +us is the time since
		   the previous event */
		say("  %8llu us +%6llu  %c ep=%02x len=%u ret=%d\n",
		    (u64) (ticks - t0) * 1000 / 1898, (u64) (ticks - prev) * 1000 / 1898,
		    raw[off + 4], raw[off + 5], len, ret);
		prev = ticks;
	}
}

static u16 slot_version(u32 slot)
{
	static u8 tmd_buf[MAX_SIGNED_TMD_SIZE] ATTRIBUTE_ALIGN(32);
	u64 tid = 0x0000000100000000ULL | slot;
	u32 size = 0;
	if (ES_GetStoredTMDSize(tid, &size) < 0 || size > sizeof(tmd_buf))
		return 0;
	if (ES_GetStoredTMD(tid, (signed_blob *) tmd_buf, size) < 0)
		return 0;
	return ((tmd *) SIGNATURE_PAYLOAD((signed_blob *) tmd_buf))->title_version;
}

/* A text console on the TV, so the bench capture shows the run. The VI
   belongs to the PPC, so it stays up across the IOS reload. */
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

/* The cIOS identity block, read the way USB Loader GX does: the first content
 * of the IOS's stored TMD starts with magic 0x1ee7c105, version, base IOS,
 * name[16] and versionstring[16]. Shows which build is running. */
static void show_cios_identity(u32 ios)
{
	u64 tid = (1ULL << 32) | ios;
	u32 tmd_len = 0;
	char path[ISFS_MAXPATH] ATTRIBUTE_ALIGN(32);
	struct { u32 magic, magicver, version, base; char name[16], vstr[16]; } *info = NULL;
	signed_blob *tmd = NULL;
	fstats *st = NULL;
	s32 fd = -1;

	if (ISFS_Initialize() < 0 || ES_GetStoredTMDSize(tid, &tmd_len) < 0 || tmd_len <= 0x1E7 ||
	    !(tmd = memalign(32, (tmd_len + 31) & ~31u)) || ES_GetStoredTMD(tid, tmd, tmd_len) < 0)
		goto fail;
	snprintf(path, sizeof(path), "/title/00000001/%08x/content/%08x.app", ios,
	         (u32) *(u8 *) ((u32) tmd + 0x1E7));
	fd = ISFS_Open(path, ISFS_OPEN_READ);
	if (fd < 0 || !(st = memalign(32, sizeof(*st))) || ISFS_GetFileStats(fd, st) < 0 ||
	    st->file_length < 0x30 || !(info = memalign(32, 64)) || ISFS_Read(fd, info, 64) < 0x30)
		goto fail;
	if (info->magic != 0x1ee7c105) {
		say("cIOS %u: no identity block (magic %08x): stock IOS?\n", ios, info->magic);
		goto done;
	}
	info->name[15] = info->vstr[15] = 0;
	say("cIOS %u: %s v%u %s base %u rev %d\n", ios, info->name, info->version, info->vstr,
	    info->base, IOS_GetRevision());
	goto done;
fail:
	say("cIOS %u: identity not readable (tmd %d, file %d)\n", ios, (int) tmd_len, (int) fd);
done:
	if (fd >= 0)
		ISFS_Close(fd);
	free(info);
	free(st);
	free(tmd);
}

static double mibps(u32 mib, u64 us)
{
	return us ? mib * 1e6 / us : 0;
}

/* --seq: sustained sequential reads, read only. Returns 0, or 1 on the first
   failed read (its SEQ line says error=, so umsbench.py fails the run). */
static int seq_bench(u32 ios, u32 sectors, u32 sector_size, u32 mib)
{
	/* MEM2, 32-byte aligned, from the bottom of the MEM2 arena: an IOS heap
	   cannot hold it (libogc's IPC heaps share 128 KiB, rvl.ld's __ipcbuffer),
	   and malloc's sbrk starts from the arena's new bottom. */
	u8 *sbuf = (u8 *) (((u32) SYS_GetArena2Lo() + 31) & ~31u);
	if ((u32) sbuf + SEQ_MAX * 512 > (u32) SYS_GetArena2Hi())
		sbuf = NULL;
	else
		SYS_SetArena2Lo(sbuf + SEQ_MAX * 512);
	u32 per_mib = 1024 * 1024 / sector_size;
	u32 start = (sectors / 2) & ~(SEQ_MAX * 512 / sector_size - 1);
	u32 avail = sectors - start;
	u32 region = mib * per_mib;

	if (!sbuf) {
		say("SEQ ios=%u error=nomem\n", ios);
		return 1;
	}
	if (region > avail)
		region = avail / per_mib * per_mib;
	if (region == 0) {
		say("SEQ ios=%u error=small drive\n", ios);
		return 1;
	}
	mib = region / per_mib;
	u32 places = avail / region;
	say("umsbench: seq: %u MiB per pass, %d passes per size, from sector %u%s\n", mib,
	    SEQ_PASSES, start, places < SEQ_N * SEQ_PASSES ?
	    " (places reused: the drive's cache may serve some)" : "");

	u32 run = 0;
	for (u32 z = 0; z < SEQ_N; z++) {
		u32 count = SEQ_SIZES[z] * 512 / sector_size;
		u64 us[SEQ_PASSES];
		if (count == 0)
			count = 1;
		for (int p = 0; p < SEQ_PASSES; p++, run++) {
			u32 lba = start + (run % places) * region;
			printf("umsbench: seq %u sectors, pass %d of %d at sector %u...\n",
			       SEQ_SIZES[z], p + 1, SEQ_PASSES, lba);
			s64 t = gettime();
			for (u32 done = 0; done < region; done += count) {
				u32 n = region - done < count ? region - done : count;
				if (rw(USB_IOCTL_UMS_READ_SECTORS, lba + done, n, sbuf, n * sector_size)) {
					say("SEQ ios=%u sectors=%u error=read lba=%u pass=%d\n", ios,
					    SEQ_SIZES[z], lba + done, p + 1);
					return 1;
				}
			}
			us[p] = ticks_to_microsecs(diff_ticks(t, gettime()));
		}
		u64 sorted[SEQ_PASSES];
		memcpy(sorted, us, sizeof(us));
		for (int i = 1; i < SEQ_PASSES; i++)
			for (int j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) {
				u64 x = sorted[j];
				sorted[j] = sorted[j - 1];
				sorted[j - 1] = x;
			}
		/* the most time is the least MiB/s */
		double med = mibps(mib, sorted[SEQ_PASSES / 2]);
		double lo = mibps(mib, sorted[SEQ_PASSES - 1]), hi = mibps(mib, sorted[0]);
		say("umsbench: seq %u sectors: %.3f MiB/s (%.3f..%.3f)\n", SEQ_SIZES[z], med, lo, hi);
		say("SEQ ios=%u sectors=%u bytes=%u mib=%u mibps=%.3f min=%.3f max=%.3f "
		    "us=%llu,%llu,%llu\n", ios, SEQ_SIZES[z], count * sector_size, mib, med, lo, hi,
		    us[0], us[1], us[2]);
	}
	return 0;
}

static int bench(int argc, char **argv)
{
	u32 ios = 249, sector_size = 0, sectors, lba;
	bool write_back = false;
	int writes = RUNS;
	int big_writes = 5;
	u32 io_timeout = 0, quirks = 0;
	bool log = false;
	int dump = 0;
	int pattern = 0;
	u32 port = 0;
	bool no_port = false;
	bool alternate = false;
	int alt_write = 0;
	bool list_slots = false;
	u32 seq_mib = 0;
	struct timing r1 = {0}, r64 = {0}, w1 = {0}, w64 = {0};
	u32 changed = 0;

	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--ios=", 6))
			ios = atoi(argv[i] + 6);
		else if (!strcmp(argv[i], "--write-back"))
			write_back = true;
		else if (!strncmp(argv[i], "--writes=", 9))
			writes = atoi(argv[i] + 9);
		else if (!strncmp(argv[i], "--timeout=", 10))
			io_timeout = strtoul(argv[i] + 10, NULL, 10);
		else if (!strncmp(argv[i], "--big-writes=", 13))
			big_writes = atoi(argv[i] + 13);
		else if (!strncmp(argv[i], "--quirks=", 9))
			quirks = strtoul(argv[i] + 9, NULL, 0);
		else if (!strcmp(argv[i], "--log"))
			log = true;
		else if (!strncmp(argv[i], "--dump=", 7))
			dump = atoi(argv[i] + 7);
		else if (!strncmp(argv[i], "--pattern=", 10))
			pattern = atoi(argv[i] + 10);
		else if (!strcmp(argv[i], "--port=none"))
			no_port = true;
		else if (!strncmp(argv[i], "--port=", 7))
			port = strtoul(argv[i] + 7, NULL, 10);
		else if (!strcmp(argv[i], "--alternate"))
			alternate = true;
		else if (!strncmp(argv[i], "--alt-write=", 12))
			alt_write = atoi(argv[i] + 12);
		else if (!strcmp(argv[i], "--slots"))
			list_slots = true;
		else if (!strncmp(argv[i], "--seq=", 6))
			seq_mib = strtoul(argv[i] + 6, NULL, 10);
	}

	console_setup();
	hbc_netlog_init();
	/* --slots: list the installed IOS 200-255 (TMD versions), read only,
	 * no IOS reload, no USB, to pick a free slot for a test cIOS */
	if (list_slots) {
		say("umsbench: installed IOS 200-255 (slot: TMD version; others empty):\n");
		for (u32 s = 200; s <= 255; s++) {
			u16 v = slot_version(s);
			if (v)
				say("  IOS%u: v%u\n", s, v);
		}
		say("RESULT slots listed\n");
		return 0;
	}
	say("umsbench: running on IOS%d v%d; slot %u holds v%u\n",
	       IOS_GetVersion(), IOS_GetRevision(), ios, slot_version(ios));

	/* Reloading IOS takes the network down: close the log, and tell libogc
	 * its network is gone, so a new hbc_netlog_init() starts it again. */
	hbc_netlog_close();
	net_deinit();
	printf("umsbench: reloading to IOS%u...\n", ios);
	s32 ret = IOS_ReloadIOS(ios);
	hbc_netlog_init();
	say("umsbench: IOS_ReloadIOS(%u) = %d; now IOS%d v%d\n", ios, ret,
	       IOS_GetVersion(), IOS_GetRevision());
	if (ret < 0 || IOS_GetVersion() != (s32) ios) {
		say("RESULT ios=%u error=reload\n", ios);
		return 1;
	}
	show_cios_identity(ios);

	/* An IOS heap is in MEM2: room for the ioctl vectors and two 32 KB buffers. */
	heap = iosCreateHeap(2 * BIG * 512 + 4096);
	fd = IOS_Open(dev_usb2, 0);
	if (heap < 0 || fd < 0) {
		say("RESULT ios=%u error=open heap=%d fd=%d\n", ios, heap, fd);
		return 1;
	}
	if (no_port)
		say("umsbench: no SET_PORT: the module's default port\n");
	else {
		s32 port_ret = IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", port);
		if (port)
			say("umsbench: SET_PORT(%u) = %d\n", port, port_ret);
	}
	if (io_timeout)
		say("umsbench: SET_TIMEOUT(%u) = %d\n", io_timeout,
		    IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_SET_TIMEOUT, "i:", io_timeout));
	if (quirks)
		say("umsbench: SET_QUIRKS(%u) = %d\n", quirks,
		    IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_SET_QUIRKS, "i:", quirks));
	printf("umsbench: starting the USB drive...\n");
	s64 t0 = gettime();
	ret = IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_INIT, ":");
	u32 init_ms = ticks_to_millisecs(diff_ticks(t0, gettime()));
	sectors = IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_GET_CAPACITY, ":i", &sector_size);
	say("umsbench: UMS_INIT = %d in %u ms; %u sectors of %u bytes\n", ret, init_ms,
	       sectors, sector_size);
	if ((s32) sectors <= 0 || (sector_size != 512 && sector_size != 4096)) {
		say("RESULT ios=%u error=nodrive init=%d\n", ios, ret);
		IOS_Close(fd);
		return 1;
	}

	/* From the IOS heap: MEM2, 32-byte aligned, as the module's DMA wants it. */
	u32 big = BIG * 512 / sector_size;
	u8 *buf = iosAlloc(heap, big * sector_size);
	u8 *orig = iosAlloc(heap, big * sector_size);
	if (!buf || !orig) {
		say("RESULT ios=%u error=nomem\n", ios);
		IOS_Close(fd);
		return 1;
	}
	lba = (sectors / 2) & ~63u;

	/* --dump=N: print the first N sectors of the test area, read only */
	for (int s = 0; s < dump && s < (int) big; s++) {
		s32 r = rw(USB_IOCTL_UMS_READ_SECTORS, lba + s, 1, buf, sector_size);
		say("umsbench: dump sector %u (read %d):\n", lba + s, r);
		for (u32 o = 0; o < sector_size; o += 32) {
			char line[96];
			int n = 0;
			for (int b = 0; b < 32; b++)
				n += snprintf(line + n, sizeof(line) - n, "%02x", buf[o + b]);
			say("  %03x %s\n", o, line);
		}
	}

	printf("umsbench: timing %d reads of 1 and %u sectors at sector %u...\n", RUNS, big, lba);
	for (int i = 0; i < RUNS; i++) {
		s64 s = gettime();
		add(&r1, s, rw(USB_IOCTL_UMS_READ_SECTORS, lba + i, 1, buf, sector_size));
	}
	for (int i = 0; i < RUNS; i++) {
		s64 s = gettime();
		add(&r64, s, rw(USB_IOCTL_UMS_READ_SECTORS, lba, big, buf, big * sector_size));
	}
	say("umsbench: read 1 sector: avg %u us, max %llu us, %u failed\n", avg(&r1),
	       r1.max_us, r1.failed);
	say("umsbench: read %u sectors: avg %u us, max %llu us, %u failed\n", big, avg(&r64),
	       r64.max_us, r64.failed);
	if (seq_mib)
		seq_bench(ios, sectors, sector_size, seq_mib);

	/* --alternate: both drives on this one fd. Per port, the capacity and a
	 * checksum of one sector must not change when the other port is used in
	 * between; the two ports reporting the very same drive is flagged (two
	 * identical clones would too: use two different drives). */
	if (alternate) {
		u32 other = !port, cap[2] = {0, 0}, sum[2] = {0, 0}, secsz[2] = {0, 0};
		u32 wrong = 0, ports[2] = {port, other};
		s32 init2;
		IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", other);
		init2 = IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_INIT, ":");
		say("umsbench: port %u UMS_INIT = %d\n", other, init2);
		for (int round = 0; round < 10; round++) {
			for (int k = 0; k < 2; k++) {
				u32 c, ss = 0, h = 0;
				IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", ports[k]);
				c = IOS_IoctlvFormat(heap, fd, USB_IOCTL_UMS_GET_CAPACITY, ":i", &ss);
				if ((s32) c <= 0 || rw(USB_IOCTL_UMS_READ_SECTORS, lba, 1, buf, ss) != 0) {
					say("umsbench: alternate round %d port %u: no drive (cap %d)\n", round,
					    ports[k], (s32) c);
					wrong++;
					continue;
				}
				sector_size = ss;
				for (u32 b = 0; b < ss; b++)
					h = h * 31 + buf[b];
				if (round == 0) {
					cap[k] = c;
					sum[k] = h;
					secsz[k] = ss;
					say("umsbench: port %u: %u sectors of %u, sector %u checksum %08x\n",
					    ports[k], c, ss, lba, h);
				} else if (c != cap[k] || h != sum[k] || ss != secsz[k]) {
					say("umsbench: alternate round %d port %u CHANGED: %u sectors, checksum %08x\n",
					    round, ports[k], c, h);
					wrong++;
				}
			}
		}
		IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", port);
		if (secsz[0])
			sector_size = secsz[0];
		say("ALTERNATE ports=%u,%u cap=%u,%u wrong=%u same_drive=%u\n", ports[0], ports[1],
		    cap[0], cap[1], wrong, (cap[0] == cap[1] && sum[0] == sum[1]));
	}

	/* --alt-write=N (with --alternate), SCRATCH drives only: on one fd, write
	 * N single sectors and N/4 64-sector blocks, switching the port before
	 * every write, each port with its own pattern; then read everything back
	 * on each port. A write that lands on the other drive shows as "foreign"
	 * (the other port's pattern), one that does not land as a mismatch. */
	if (alt_write > 0 && alternate) {
		u32 base = lba + 2048, bad[2] = {0, 0}, foreign[2] = {0, 0}, wfail = 0;
		u32 nbig = alt_write / 4 ? alt_write / 4 : 1, seed[2] = {0xA0A00000u ^ (u32) gettime(), 0};
		struct timing aw[2] = {{0}, {0}};
		seed[1] = ~seed[0];
		say("umsbench: ALT-WRITE at sector %u: %d single + %u x %u-sector writes, port switched "
		    "before each\n", base, alt_write, nbig, big);
		for (int i = 0; i < alt_write + (int) nbig; i++) {
			for (u32 k = 0; k < 2; k++) {
				bool is_big = i >= alt_write;
				u32 sec = is_big ? base + 512 + (i - alt_write) * big : base + i;
				u32 cnt = is_big ? big : 1;
				u32 *w = (u32 *) buf;
				for (u32 s = 0; s < cnt * sector_size / 4; s++)
					w[s] = seed[k] ^ ((sec + s / (sector_size / 4)) * 0x9E3779B1u) ^
					       ((s % (sector_size / 4)) * 0x85EBCA77u);
				IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", k);
				s64 s0 = gettime();
				s32 wr = rw(USB_IOCTL_UMS_WRITE_SECTORS, sec, cnt, buf, cnt * sector_size);
				add(&aw[k], s0, wr);
				if (wr)
					wfail++;
			}
		}
		for (u32 k = 0; k < 2; k++) {
			IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", k);
			for (int i = 0; i < alt_write + (int) nbig; i++) {
				bool is_big = i >= alt_write;
				u32 sec = is_big ? base + 512 + (i - alt_write) * big : base + i;
				u32 cnt = is_big ? big : 1;
				for (u32 s = 0; s < cnt; s++) {
					u32 *w = (u32 *) buf;
					bool ok = true, other = true;
					if (rw(USB_IOCTL_UMS_READ_SECTORS, sec + s, 1, buf, sector_size) != 0) {
						bad[k]++;
						continue;
					}
					for (u32 q = 0; q < sector_size / 4 && (ok || other); q++) {
						u32 x = ((sec + s) * 0x9E3779B1u) ^ (q * 0x85EBCA77u);
						ok = ok && w[q] == (seed[k] ^ x);
						other = other && w[q] == (seed[!k] ^ x);
					}
					if (!ok) {
						bad[k]++;
						if (other)
							foreign[k]++;
					}
				}
			}
		}
		IOS_IoctlvFormat(heap, fd, USB_IOCTL_SET_PORT, "i:", port);
		say("umsbench: alt-write port %u: %u writes avg %u us (1 or %u sectors), max %llu us, %u failed\n",
		    0, aw[0].n, avg(&aw[0]), big, aw[0].max_us, aw[0].failed);
		say("umsbench: alt-write port %u: %u writes avg %u us, max %llu us, %u failed\n", 1, aw[1].n,
		    avg(&aw[1]), aw[1].max_us, aw[1].failed);
		say("ALTWRITE ports=0,1 write_failed=%u bad=%u,%u foreign=%u,%u\n", wfail, bad[0], bad[1],
		    foreign[0], foreign[1]);
	}

	/* --pattern=N, for a SCRATCH drive only (it overwrites sectors): write
	 * known data that differs from what is there, read it back, compare.
	 * N single-sector writes at lba..lba+N-1, then N/4 (at least 1)
	 * 64-sector writes after them. A write that reports success but lands
	 * stale data (a CBW, an earlier buffer) shows up as a mismatch. */
	if (pattern > 0) {
		struct timing p1 = {0}, p64 = {0};
		u32 bad = 0, cbw = 0, seed = (u32) gettime();
		int nbig = pattern / 4 ? pattern / 4 : 1;
		u32 big_lba = lba + ((pattern + 63) & ~63);
		say("umsbench: PATTERN test at sector %u (seed %08x): writes data that differs\n",
		    lba, seed);
		for (int i = 0; i < pattern; i++) {
			u32 *w = (u32 *) buf;
			for (u32 k = 0; k < sector_size / 4; k++)
				w[k] = seed ^ ((lba + i) * 0x9E3779B1u) ^ (k * 0x85EBCA77u);
			printf("umsbench: pattern write sector %u (#%d of %d)...\n", lba + i, i + 1, pattern);
			s64 s = gettime();
			add(&p1, s, rw(USB_IOCTL_UMS_WRITE_SECTORS, lba + i, 1, buf, sector_size));
		}
		for (int j = 0; j < nbig; j++) {
			u32 *w = (u32 *) buf;
			u32 base = big_lba + j * big;
			for (u32 k = 0; k < big * sector_size / 4; k++)
				w[k] = seed ^ ((base + k / (sector_size / 4)) * 0x9E3779B1u) ^
				       ((k % (sector_size / 4)) * 0x85EBCA77u);
			printf("umsbench: pattern write %u sectors at %u (#%d of %d)...\n", big, base, j + 1, nbig);
			s64 s = gettime();
			add(&p64, s, rw(USB_IOCTL_UMS_WRITE_SECTORS, base, big, buf, big * sector_size));
		}
		/* read everything back, one sector at a time, and compare */
		printf("umsbench: reading the pattern back...\n");
		u32 total = pattern + nbig * big;
		for (u32 n = 0; n < total; n++) {
			u32 sec = n < (u32) pattern ? lba + n : big_lba + (n - pattern);
			if (rw(USB_IOCTL_UMS_READ_SECTORS, sec, 1, buf, sector_size) != 0) {
				bad++;
				continue;
			}
			u32 *w = (u32 *) buf;
			bool ok = true;
			for (u32 k = 0; k < sector_size / 4 && ok; k++)
				ok = w[k] == (seed ^ (sec * 0x9E3779B1u) ^ (k * 0x85EBCA77u));
			if (!ok) {
				if (!memcmp(buf, "USBC", 4))
					cbw++;
				if (bad++ < 4)
					say("umsbench: MISMATCH at sector %u: %08x %08x %08x %08x\n", sec,
					    (unsigned) w[0], (unsigned) w[1], (unsigned) w[2], (unsigned) w[3]);
			}
		}
		say("umsbench: pattern 1-sector writes: avg %u us, max %llu us, %u failed\n",
		    avg(&p1), p1.max_us, p1.failed);
		say("umsbench: pattern %u-sector writes: avg %u us, max %llu us, %u failed\n",
		    big, avg(&p64), p64.max_us, p64.failed);
		say("PATTERN ios=%u sectors=%u w1_us=%u w1_failed=%u w64_us=%u w64_failed=%u "
		    "mismatched=%u cbw=%u\n", ios, total, avg(&p1), p1.failed, avg(&p64), p64.failed,
		    bad, cbw);
	}

	if (write_back) {
		/* Put back exactly what is there: read, write the same bytes. */
		if (rw(USB_IOCTL_UMS_READ_SECTORS, lba, big, orig, big * sector_size) != 0) {
			say("RESULT ios=%u error=readorig\n", ios);
			IOS_Close(fd);
			return 1;
		}
		for (int i = 0; i < writes; i++) {
			printf("umsbench: writing sector %u (#%d of %d), waiting for the drive...\n",
			       lba + (i % big), i + 1, writes);
			s64 s = gettime();
			add(&w1, s, rw(USB_IOCTL_UMS_WRITE_SECTORS, lba + (i % big), 1,
				       orig + (i % big) * sector_size, sector_size));
			say("umsbench: write 1 sector #%d: %llu us\n", i,
			       ticks_to_microsecs(diff_ticks(s, gettime())));
		}
		for (int i = 0; i < (writes < big_writes ? writes : big_writes); i++) {
			printf("umsbench: writing %u sectors at %u (#%d), waiting for the drive...\n",
			       big, lba, i + 1);
			s64 s = gettime();
			add(&w64, s, rw(USB_IOCTL_UMS_WRITE_SECTORS, lba, big, orig, big * sector_size));
		}
		if (rw(USB_IOCTL_UMS_READ_SECTORS, lba, big, buf, big * sector_size) != 0 ||
		    memcmp(buf, orig, big * sector_size) != 0)
			changed = 1;
		say("umsbench: write 1 sector: avg %u us, max %llu us, %u failed\n", avg(&w1),
		       w1.max_us, w1.failed);
		say("umsbench: write %u sectors: avg %u us, max %llu us, %u failed\n", big,
		       avg(&w64), w64.max_us, w64.failed);
		say("umsbench: data after write-back %s\n", changed ? "DIFFERS" : "unchanged");
	}
	if (log)
		print_log();

	IOS_Close(fd);
	say("RESULT ios=%u rev=%d init_ms=%u r1_us=%u r1_max=%llu r64_us=%u w1_us=%u "
	       "w1_max=%llu w64_us=%u failed=%u changed=%u\n", ios, IOS_GetRevision(), init_ms,
	       avg(&r1), r1.max_us, avg(&r64), avg(&w1), w1.max_us, avg(&w64),
	       r1.failed + r64.failed + w1.failed + w64.failed, changed);
	return 0;
}

int main(int argc, char **argv)
{
	int rc = bench(argc, argv);
	save_report();
	/* Leave the result on the TV for a moment before HBC comes back */
	printf("umsbench: done (report saved to sd:/umsbench.txt); back to HBC in 3 s\n");
	sleep(3);
	return rc;
}
