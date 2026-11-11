/*
 * populate: copy a file set into a FAT or exFAT volume image with FatFs R0.16
 * (the library the cIOS FAT module is built on), on the PC.
 *
 *     populate IMAGE STAGEDIR MANIFEST
 *
 * IMAGE is a bare volume (no partition table), already formatted by mkfs.exfat
 * or mkfs.vfat. MANIFEST lines are "path<TAB>size<TAB>crc"; each path is copied
 * from STAGEDIR (UTF-8 names), and its parent directories are made. Build
 * (see mkimg.sh): the module's ff.c and ffunicode.c with a ffconf.h whose
 * FF_LFN_UNICODE is 2 (UTF-8 paths).
 *
 * The volume is written by FatFs, and the result is checked by the PC's
 * fsck.exfat / fsck.vfat; what the Wii reads back is compared with the
 * manifest, which does not come from FatFs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#ifdef _WIN32
#include <windows.h>
/* names in the manifest are UTF-8; the C runtime's fopen is not */
static FILE *fopen_utf8(const char *name, const char *mode)
{
	wchar_t w[1200], m[8];
	MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 1200);
	MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 8);
	return _wfopen(w, m);
}
#else
#define fopen_utf8 fopen
#endif

PARTITION VolToPart[FF_VOLUMES] = {{0, 0}, {1, 0}};
static FILE *img;
static unsigned long img_sectors;

DWORD get_fattime(void) { return 0x5A2F0000; }
DSTATUS disk_status(BYTE p) { (void) p; return 0; }
DSTATUS disk_initialize(BYTE p) { (void) p; return 0; }
DRESULT disk_read(BYTE p, BYTE *b, LBA_t s, UINT n)
{
	(void) p;
	if (fseek(img, (long) (s * 512), SEEK_SET) || fread(b, 512, n, img) != n)
		return RES_ERROR;
	return RES_OK;
}
DRESULT disk_write(BYTE p, const BYTE *b, LBA_t s, UINT n)
{
	(void) p;
	if (fseek(img, (long) (s * 512), SEEK_SET) || fwrite(b, 512, n, img) != n)
		return RES_ERROR;
	return RES_OK;
}
DRESULT disk_ioctl(BYTE p, BYTE c, void *b)
{
	(void) p;
	switch (c) {
	case CTRL_SYNC: fflush(img); return RES_OK;
	case GET_SECTOR_COUNT: *(LBA_t *) b = img_sectors; return RES_OK;
	case GET_SECTOR_SIZE: *(WORD *) b = 512; return RES_OK;
	case GET_BLOCK_SIZE: *(DWORD *) b = 1; return RES_OK;
	}
	return RES_PARERR;
}

static void die(const char *what, const char *path, int fr)
{
	fprintf(stderr, "populate: %s %s: FatFs error %d\n", what, path, fr);
	exit(1);
}

int main(int argc, char **argv)
{
	static FATFS fs __attribute__((aligned(32)));
	char line[1024], path[1024], full[1100];
	static unsigned char buf[65536];
	FILE *list;
	int fr;

	if (argc != 4) {
		fprintf(stderr, "usage: populate IMAGE STAGEDIR MANIFEST\n");
		return 2;
	}
	img = fopen(argv[1], "r+b");
	if (!img || fseek(img, 0, SEEK_END)) {
		perror(argv[1]);
		return 1;
	}
	img_sectors = ftell(img) / 512;
	if ((fr = f_mount(&fs, "0:", 1)))
		die("mount", argv[1], fr);
	list = fopen(argv[3], "r");
	if (!list) {
		perror(argv[3]);
		return 1;
	}
	while (fgets(line, sizeof(line), list)) {
		char *tab = strchr(line, '\t');
		FIL f;
		FILE *in;
		size_t n;

		if (!tab)
			continue;
		*tab = 0;
		snprintf(path, sizeof(path), "0:/%s", line);
		for (char *s = path + 3; (s = strchr(s, '/')); s++) {
			*s = 0;
			fr = f_mkdir(path);
			if (fr && fr != FR_EXIST)
				die("mkdir", path, fr);
			*s = '/';
		}
		snprintf(full, sizeof(full), "%s/%s", argv[2], line);
		in = fopen_utf8(full, "rb");
		if (!in) {
			perror(full);
			return 1;
		}
		if ((fr = f_open(&f, path, FA_WRITE | FA_CREATE_NEW)))
			die("create", path, fr);
		while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
			UINT w;
			if ((fr = f_write(&f, buf, (UINT) n, &w)) || w != n)
				die("write", path, fr);
		}
		if ((fr = f_close(&f)))
			die("close", path, fr);
		fclose(in);
	}
	fclose(list);
	f_mount(NULL, "0:", 0);
	fclose(img);
	return 0;
}
