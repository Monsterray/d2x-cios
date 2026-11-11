#!/bin/sh
# Build a test disk image for fatcheck: an MBR with an exFAT partition 0 and a
# FAT32 partition 1, both holding the same file set (mkfiles.py). Two steps,
# because the exFAT volume is filled on the PC with FatFs (populate.c; the
# container has no exFAT driver and FUSE hangs in it):
#
#   1. python mkfiles.py STAGE LABEL MANIFEST     (any Python 3.9+)
#   2. docker run --rm -v DIR:/work -v OUT:/out debian:trixie-slim \
#          sh /work/mkimg.sh LABEL format        -> /out/ex-LABEL.img, fat-LABEL.img
#   3. populate ex-LABEL.img STAGE MANIFEST      (host build of populate.c)
#   4. docker ... sh /work/mkimg.sh LABEL assemble  -> /out/disk-LABEL.img
#
# FAT32 is filled here with mcopy (not FatFs). tools/fatcheck.py runs all four.
set -e
LABEL=$1
STEP=$2
OUT=/out
export DEBIAN_FRONTEND=noninteractive
if ! command -v mkfs.exfat >/dev/null; then
	apt-get update -qq
	apt-get install -y -qq exfatprogs dosfstools mtools fdisk >/dev/null
fi

EXFAT_SECT=32768     # 16 MiB
FAT32_SECT=73728     # 36 MiB (FAT32 needs 65525 clusters; 1 sector each)
P1=2048
P2=$((P1 + EXFAT_SECT))
TOTAL=$((P2 + FAT32_SECT))

case $STEP in
format)
	rm -f $OUT/ex-$LABEL.img $OUT/fat-$LABEL.img
	truncate -s $((EXFAT_SECT * 512)) /tmp/ex.img
	mkfs.exfat -L "EXFAT$LABEL" /tmp/ex.img >/dev/null
	cp /tmp/ex.img $OUT/ex-$LABEL.img
	truncate -s $((FAT32_SECT * 512)) /tmp/fat.img
	mkfs.vfat -F 32 -S 512 -s 1 -n "FAT32$LABEL" /tmp/fat.img >/dev/null
	mcopy -s -i /tmp/fat.img /stage/* ::
	fsck.vfat -n /tmp/fat.img
	cp /tmp/fat.img $OUT/fat-$LABEL.img
	;;
assemble)
	fsck.exfat $OUT/ex-$LABEL.img
	img=/tmp/disk.img
	truncate -s $((TOTAL * 512)) $img
	printf 'label: dos\nstart=%s, size=%s, type=7\nstart=%s, size=%s, type=c\n' \
		$P1 $EXFAT_SECT $P2 $FAT32_SECT | sfdisk -q $img
	dd if=$OUT/ex-$LABEL.img of=$img bs=512 seek=$P1 conv=notrunc status=none
	dd if=$OUT/fat-$LABEL.img of=$img bs=512 seek=$P2 conv=notrunc status=none
	sfdisk -l $img
	cp $img $OUT/disk-$LABEL.img
	ls -l $OUT/disk-$LABEL.img
	;;
esac
