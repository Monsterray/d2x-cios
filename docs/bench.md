# Bench results

Scope: measurements from the dev Wii (devwii) and lrwii, in date order. The fixes they led to, and the open findings, are in [REVIEW.md](../REVIEW.md). The SD speed work (request size, the model and its test plan) is in [sd-speed.md](sd-speed.md).

Contents:

- [Bench results (dev Wii, 2026-10-23)](#bench-results-dev-wii-2026-10-23): USB
- [`+next` on both Wiis (2026-11-05)](#next-on-both-wiis-2026-11-05): USB and SD
- [Network over Wi-Fi (devwii, 2026-11-06 and 2026-11-08)](#network-over-wi-fi-devwii-2026-11-06-and-2026-11-08): Wi-Fi
- [SD speed: cluster-run coalescing in the FAT module (lrwii, 2026-11-10)](#sd-speed-cluster-run-coalescing-in-the-fat-module-lrwii-2026-11-10): SD

## Bench results (dev Wii, 2026-10-23)

| Kind | Change | Check |
| --- | --- | --- |
| Measurement | The slot 249 cIOS that was installed before (an unknown d2x build, v65535) gave these times. 1-sector read 653 us. 64-sector read 1.5 ms. **The first 1-sector write after reads took 192 s.** The next two writes took 1.3 ms. 64-sector writes took 3.3 ms. Data unchanged after the write-back. | `tests/wii/umsbench.py -- --ios=249 --write-back --writes=3` |
| Measurement | **USB Loader GX end to end (2026-10-24).** GX bench build 3c18015c, 3 runs each on the scratch Memorex. The mr10 build (bc12c74) and upstream 33ad1ee are equal. Single-sector write (FSInfo, own bytes, no skip): 2.0-3.3 ms, with the bytes verified. GX's exit unmount with its unchanged-sector skip OFF: 13-14 ms (whole exit 0.73-0.87 s). Settings save: 14-18 ms. 0 failed writes in 6 runs. Reads are about 0.1 ms faster on the mr10 build (boot sector 0.48 against 0.59 ms). The 2026-10-23 baseline was that drive: old cIOS on the SanDisk, unmount 21-223 s, FSInfo rewrite never returned. | GX session jobs 20261024-210439-f55226, -210440-3986f8, -210440-0c5e8e (fork), and 20261024-210739-d3374c, -ae714a, -1ea93c (upstream). |
| Measurement | **A full disc dump through USB Loader GX (2026-10-25).** The drive is lrwii's new 8 GB FAT32 scratch drive. The old r65535 cIOS (slot 249) froze at 16.53 MB. GX's exit then hung on the unmount. `d2x-v11.1.0-rc1` (3a570be, slot 247) dumped New Super Mario Bros. Wii (SMNE01, 350 MB) in 223.8 s: 11275 USB writes, 369 MB, 0 failed, longest 521 ms. It also made 11275 reads (GX's libfat reads each cache page before writing it). The longest read took 4962 ms and was the only request over 2 s. It looks like one recovered stall (a 1 s transfer timeout plus recovery), and a debug-log run is worth doing. | Main USBLoaderGX session job 20261025-000218-3cb697 (GX `-ios=247`, IoGuard on). |
| Tools | Installed `d2x-v11-beta3-mr1` (build at fa5d8d8, base 56) to slot 249 with the d2x installer's `--auto` mode (local patched installer). Read back: slot 249 holds v21011, boots, mounts the drive and reads at the same speed. | `tests/wii/install_cios.py` (TV recorded), then `umsbench.py` read-only. |

## `+next` on both Wiis (2026-11-05)

`+next` is the size-work commit 2b8a692 built with `SDIO_HIGH_SPEED`. It contains the EHCI write fixes, SD high speed (CMD6 sent as BC), the USBS fixes with 16 KB transfers, and the size work. It is installed on devwii 249/56, 250/57, 251/38 and 252/58, and on lrwii 252/56 and 253/58. lrwii's 247 (rc1) is the reference. Slot 249 (r65535) is untouched.

| Kind | Result | Check |
| --- | --- | --- |
| Measurement | **USB reads, devwii, all four bases, read-only.** 64 sectors: 1501-1638 us on EHCI, 4001 us on base 58 (10002 us before the 16 KB change). 1 sector: 450-492 us on EHCI, 2991 us on base 58. 0 failed, the same as before the size work. | `umsbench.py`, job 20261105-105523-524822 |
| Measurement | **USB writes, lrwii scratch drive.** Write-back on 252/56: 1 sector in about 740 us (the first after reads 18 ms), 64 sectors in 4.9 ms. On 253/58: 1 sector in about 2.4 ms, 64 sectors in 6.6 ms. Data unchanged. Pattern test on 252: 544 sectors written and read back, 0 mismatched, 0 failed. | jobs 20261105-114644-56d600 and the `--pattern=32` run |
| Measurement | **SD high speed.** The CMD6 answer arrives as BC (as ADTC it was all zero), and the card switches. 64-sector reads: devwii 9.97 MB/s against 6.85 at default speed (+45%). lrwii 6.23 against 4.87 on rc1 (+28%). The forced fallback works (debug build), and the data is the same before and after. 0 failed. | `sdbench.py`, and the 0x22 record in a `SDIO_HS_DEBUG` build |
| Measurement | **USB Loader GX installs the retail disc (SMNE01, 350 MB) to USB on lrwii.** 252/56 took 215 s (write 3864 KiB/s, longest 441 ms). 253/58 took 260 s (3060 KiB/s, longest 439 ms). rc1 247 took 224 s, r65535 216 s. No request over 2 s, no drive error, disc reads about 19 MB/s. | Main USBLoaderGX jobs 20261105-115903-bb504b and -4405a4 |
| Finding | **IOS58 `/dev/usb/ven` takes at most 16 KB per bulk transfer.** One 32 KB direct transfer never returned (devwii, 2026-11-05), and the console needed a power cycle. The 8 s deadline cannot help, because the IPC call itself blocks. USBS now sends 16 KB pieces on both paths. Each transfer costs about 1 ms whatever its size. Never raise it without a timeout that IOS itself enforces. | umsbench on `+usbs` (6609779), then `+usbs16` / `+next` |
| Finding | **A read in a WBFS gap through Nintendo's DI module (0x71) hangs IOS.** `DIP_GAP_ERROR` does not prevent it. On lrwii `+gaperr` (246) the DIP trace showed `Z ZERO GAP`, then `X FRAG FAIL 04`. Then -4 returned for the a8 and for the 0x71 (`d DI back 71 fffffffc`, `c cmd out 71 fffffffc`). Nothing came after it, and the app's call never returned. The hang is in the DI module after d2x hands back the error. The zero fill fails the DI module's hash check and ends in the same place. A stored read (0x300000) returned 0 in 9 ms. Real games never read a gap, so keep the zero fill. `DIP_GAP_ERROR` stays a debug flag, and gap reads on other slots need not be repeated. | GX bench build (usbloadergx-bench e71d4420, `--mode launch --allow-di-reads --dip-trace --one 32768`), on lrwii with Monty there |
| Open | **Disc boot through USB Loader GX goes to a black screen on lrwii.** It does so on `+next` 252 and on rc1 247 alike. GX reloads to the cIOS and runs the disc's apploader to its end. Its boot.log stops at "Shutting down devices...", so the hang is at or after GX's jump to the game. Since rc1 does the same, it is GX's boot path, handed to the Main USBLoaderGX session. A USB game boot uses the same path and has not been tried. | Main USBLoaderGX jobs 20261105-131528-38f6bc and 20261105-133105-0daf8e |

## Network over Wi-Fi (devwii, 2026-11-06 and 2026-11-08)

`tests/wii/netbench.py` (Wii side `tests/wii/netbench`): the Wii listens and the PC drives it. All runs were on devwii's Wi-Fi (802.11b/g, no USB LAN adapter yet), 4 MB per TCP run. Jobs 20261106-140803-5e04a2 (stock IOS 58, 56, 57 and 38, and cIOS 249/56, 250/56 `+dbg`, 252/58 `+dbg`) and 20261108-105831-fb9105 (IOS58, cIOS 249/56, 251/38).

| Kind | Result | Check |
| --- | --- | --- |
| Measurement | **Cost per IOS call, from the PowerPC.** ES GetTitleID 65 us. SO GETHOSTID 77-85 us. `net_poll` with timeout 0 130-138 us. 16 KB memcpy into libogc's MEM2 network heap 56 us. A real UDP send takes 1.4-1.6 ms whatever its size (the 195 us in the first job was the call failing with EINVAL). | `calls 1000` |
| Measurement | **The IOS ARM is idle during transfers.** A second thread timed an ES call every 2 ms. It took 65 us idle, and 67-74 us average and 196 us at most during TCP and UDP transfers. The network modules wait. They don't compute. | `probe 1` |
| Measurement | **TCP.** Wii to PC 94-381 KB/s, PC to Wii 300-830 KB/s. 16 KB calls are best on a good run, and the spread between runs is larger than between IOSes. Sends stalled for up to 14 s (retransmits). Echo round trip: 1 byte 5-6 ms, 1400 bytes 7-21 ms, 16 KB 100-155 ms. The PC's ICMP ping to the Wii averages 10-11 ms (2-84 ms). | `tx`/`rx`/`ping` |
| Measurement | **The UDP cap is below the stack.** Wii to PC: IOS accepts 3000 datagrams of 1400 bytes at 1.2-1.6 MB/s. The PC receives only 684-1504 of them, at 310-537 KB/s. The Wii drops the rest. 256-byte datagrams: about 650 per second (150-176 KB/s), all delivered. PC to Wii: everything arrives up to 256 KB/s. Above that the Wii receives 420-550 KB/s whatever the PC sends, and the rest is lost. One receive call takes about 275 us. | `utx`/`urx` |
| Measurement | **The Wi-Fi chip's SDIO bus is not the limit.** The Wi-Fi SD host controller (0x0D080000) reads host control 0x02 (4-bit, high speed off). It reads clock control 0x0107. That is divisor 1 of the 48 MHz base (24 MHz), about 12 MB/s raw. The traffic uses about 4% of it. The SD slot (0x0D070000) reads 0x06 and divisor 0 (high speed, 48 MHz). Same on IOS58, 249/56 and 251/38 (AHBPROT 0xffffffff in all). | `regs` |
| Finding | **IOS refuses every TCP socket buffer size.** `SO_SNDBUF`/`SO_RCVBUF` on a TCP socket return -22 for 8, 16, 32, 48 and 64 KB. A UDP socket takes up to 32 KB. So the 32 KB `SO_RCVBUF` that libogc's `net_socket` sets on every socket never takes effect on TCP. `TCP_NODELAY` (level 6, option 1) returns -109. | `buf`/`nodelay` |
| Finding | **IOS's sockaddr is 8 bytes.** `net_sendto` with a length of 16 returns -22 on a real Wii (Dolphin accepts it). Found earlier in hbc-reborn's `discover.c`. | first job's `utx` |
| Measurement | **A cIOS is as fast as its base IOS.** d2x does not touch the network modules. SO, NCD, WD and ETH come from the base IOS unchanged. The cIOS slots fall within the stock IOSes' spread. Network start-up after a reload took 4.4-10.9 s. One start on 251/38 timed out (-116 after 16 s) and worked on the next run. | both jobs |

## SD speed: cluster-run coalescing in the FAT module (lrwii, 2026-11-10)

Results and discussion are in [sd-speed.md](sd-speed.md). `tests/wii/sdbench.py` on lrwii 252/56 and 253/58, develop 8b774f2 against the cluster-run build (`+sdsp`).

| Kind | Result | Check |
| --- | --- | --- |
| Measurement | **Before (develop), read only.** Raw sweep a = 1945 us, b = 37.3 us per sector, 7.3 MiB/s at 64 sectors, 10.8 at 255. FAT file reads in 128 KB and 512 KB calls: 5.8-7.1 MiB/s. | jobs 20261110-230421-088f49 (252), 20261110-230422-b50e7b (253) |
| Measurement | **FAT write, before and after.** 2 MB in 32 KB and 128 KB calls. The readback CRC matches. 4.39 and 5.45 MiB/s before, 5.55 and 5.57 after. Writes only `/sdbench/w.tmp`, deleted. | jobs 20261110-230422-ab21b9 (before), 20261110-233218-263e16 (after) |
| Measurement | **After (`+sdsp` build), read only.** Raw sweep unchanged (control). FAT reads in 128 KB and 512 KB calls 7.9-9.6 MiB/s. CRCs match the PC's. | jobs 20261110-233435-ee6bf1 (252), 20261110-233217-8e3dbc and 20261110-233436-677776 (253) |
| Measurement | **A/B on one placed file, 253.** develop 5.78-5.80 and 5.81 MiB/s at 128 and 512 KB calls, `+sdsp` 8.01-8.04 and 9.15-9.20. 16 and 32 KB calls identical (3.57, 5.69). | jobs 20261110-234038-ffa606 (develop reinstalled), 20261110-234038-f4d995 (`+sdsp` back), file put by 20261110-234037-0054ff |
| Install | **`+sdsp` build into 252/56 and 253/58.** `iosdump.py check` all good. FAT module 25344 to 25504 bytes, the rest the same but for the build date. Backups in `d2x-cios-releases/ios-backups/lrwii-sdsp-252-20261110-232050` and `-253-20261110-232123`. | job 20261110-231105-3d1ade |
| Finding | **lrwii's SD card is nearly full (about 4 MB free)** while other sessions write to it. `--fat-upload 16` fails with ENOSPC, so use `--fat-upload 4`. sdbench's first version could not run (`iosCreateHeap` -22 for a 134 KB heap). Fixed in 3abc0c4. | job 20261110-223727-31b067 |

## fatcheck: the FAT module on a Wii

`tests/wii/fatcheck` tests the cIOS FAT module (`/dev/fat`, FatFs R0.16, FAT32 and exFAT, see [fatfs.md](fatfs.md)) on a real drive or the SD card.

How to run it:

1. Build the program: `make -C tests/wii/fatcheck` (devkitPPC and libogc; on Windows, the devkitPro MSYS2 `make` with `DEVKITPRO` and `DEVKITPPC` set, and `TMP` pointing at a folder you can write).
2. Make the test images (Docker, and clang or gcc): `python tests/wii/fatcheck/mkimages.py OUTDIR A B`. This writes `disk-A.img` and `disk-B.img` (MBR, partition 0 exFAT, partition 1 FAT32) and `manifest-A.txt` / `manifest-B.txt` (path, size, CRC32 of every file). Put an image on a **scratch** drive: copy it to the SD card and run fatcheck with `--writeimg=sd:/disk-A.img --image-port=P`. That overwrites the drive's partition table.
3. Queue it, with the drive in port P (`--port=0` is the bottom rear port): `python bench/wiibench.py add --wii lrwii -- python tests/wii/fatcheck.py -- --ios=252 --dev=usb --port=0 [--part=N]`. `--dev=sd` tests the SD card (`--root=DIR` walks only one folder; a whole card takes too long). `--video S` records the TV.
4. Read the report: fatcheck prints `FILE path size crc` for every file and a last line `RESULT ...`. Compare the `FILE` lines with the manifest. The script exits 0 when `RESULT` is there and no `error=`.

Options for writes (scratch drives only): `--write` makes `/d2xtest`, writes files of odd sizes, reads them back, renames, deletes, unmounts, mounts again and checks the data was flushed. `--raw-port=Q` opens `/dev/usb2` as a second client on port Q while the FAT module holds its drive. `umsbench --alternate --alt-write=N` writes through both ports on one fd and checks that each drive got only its own data (an `ALTWRITE` line).

Run read paths first. A USB test can hang IOS, and a hang needs a power cycle: run write tests with someone at the Wii.

Results (lrwii, slot 252 = d2x v21011 base 56 `+sdsp`, 2026-12-13, read only, the branch rebased on develop b35d341; reports in the wii-bench runs folder):

| Kind | Result | Check |
| --- | --- | --- |
| Measurement | **exFAT on a real drive, read.** USB port 0 (the bottom rear port) holds disk image A on a 61439999-sector drive. MOUNT_USB of partition 0 (exFAT) took 795 ms, the tree walk 510 ms. All 11 files match `manifest-A.txt` (size and CRC32; made again with `mkimages.py`), `fails=0`. This is also the first exFAT read on a real drive: the Nov 11 run never got that far. | job 20261213-210005-3d00f7 |
| Measurement | **FAT32 partition 1 of the same drive.** Mounts (795 ms), 4 files listed with CRCs and 2 large files skipped by `--crc-max`; `fails=0`. The partition holds the drive's own game files, not image A's FAT32 half, so there is no manifest to compare to. | job 20261213-210006-a386da |
| Measurement | **SD card (FAT32).** The card mounts in 91 ms. A walk of one folder (`--root=bootmii`) takes 203 ms, `fails=0`. | job 20261213-210006-f63d0f |
| Finding | **A whole-card walk filled fatcheck's 32 KB report buffer** (about 680 lines) so the saved report had no `RESULT` line and the job exited 1, although the walk finished (job 20261213-205209-026895). The buffer is 64 KB now, the last 1 KB is kept for `RESULT` and `FAIL` lines, and a cut report says `REPORT TRUNCATED`. | job 20261213-205209-026895 |
| Finding | **Port 1 mounts nothing:** `MOUNT_USB` returns -101 and GETPARTITION -1 on port 1 (874 ms). No drive was known to be in the top rear port, so this is not yet a result. | job 20261213-210006-87b4fb |
| Measurement | **Slot 253 (size-pass build, base 58, USBS, exFAT FAT module), read only.** SD one-folder walk: `fails=0`. USB `--port=0`: MOUNT_USB returns -101 in 46 ms. USB `--port=1`: mounts (71 ms) and the exFAT partition 0 of image A matches the manifest, 11 of 11 files, `fails=0` (walk 2160 ms against 510 ms on base 56). USBS has no port concept (docs/usb-ports.md): the drive in IOS58's list shows up as port 1 here, so on base 58 use `--port=1`. | jobs 20261213-214016-eac4cf, -2014a1, 20261213-214139-82440e |
| Measurement | **Writes, 2026-12-13, lrwii 252, both drives scratch (sector count checked first by a read-only `umsbench --alternate`: port 0 15764479, port 1 61439999; neither is the SanDisk 60088319).** `fatcheck --write` on port 0: exFAT partition 0 and FAT32 partition 1 both `fails=0` (1 MiB file written in 527 and 248 ms, read back 106 and 104 ms, CRC right after a remount). `--raw-port=1` beside the FAT module on port 0: `TWOPORT rounds=16 raw_bad=0 fat_bad=0`. | jobs 20261213-215447-a2b1dc, -215549-82754c, -215619-56e67d |
| Measurement | **Port 1 (the 61439999-sector drive) writes fine.** `--writeimg` of image B (108544 sectors, 55.6 MB) with raw sector writes: 18.1 s, read back in 13.5 s, 0 failed, 0 mismatched. `fatcheck --write` on image B: exFAT `fails=0` (1 MiB in 253 ms), FAT32 `fails=0` (516 ms). `umsbench --port=1 --write-back` and `--pattern=8`: 0 failed, 1 sector 0.6-0.9 ms, 64 sectors 2.7-3.4 ms. So the slow drive-B writes of Nov 11 do not come from the drive or from port 1 as such. | jobs 20261213-220349-ab9c77, -221144-6f491f, -221555-39559d, -220007-017cb4, -220131-e0afe9 |
| Measurement | **Slot 253 (base 58), exFAT write through `--port=1`:** `fails=0`, 1 MiB in 1189 ms and read back in 407 ms (about 4.7x slower than base 56's 253 ms, the USBS 16 KB transfers). | job 20261213-221647-006e1b |
| Finding | **A write right after SET_PORT to the other port fails on port 1.** `umsbench --alternate --alt-write=16` on 252: all 20 writes to port 1 failed, each after 7.5 s, while the 20 writes to port 0 took 2.0 ms on average with none failed (`ALTWRITE write_failed=20 bad=0,272`; the same alternating reads of both drives are right, `wrong=0`). Without switching, port 1 writes are fine (rows above). The drive's own data was not touched (port 1 reads back the old data), and the next jobs ran normally, no hang. This is the first sign of a bug in the per-port state that `USBStorage_Select()` parks and loads (`source/ehci-module/tinyehci/usbstorage.c`); the first suspect is state a read leaves right but a write does not, not yet found. A test for it belongs in `tests/host/ums/sim.c`. | job 20261213-215648-02ef08 |
| Open | **Not run:** the `+dbg` build, and the default-port-1 path (bottom drive unplugged).
