# FatFs R0.16 and exFAT in the FAT module

The FAT module is `source/fat-module`. It is the `/dev/fat` device that `FAT.app` provides for SD cards, USB drives and emulated NAND. It used FatFs R0.08b (2010). It now uses **FatFs R0.16** with exFAT on. An exFAT drive mounts, lists, reads and writes like a FAT32 drive. FAT12/16/32 read and write as before.

## Why R0.16

exFAT came with FatFs R0.12 (2016). R0.08b has no exFAT code. It has no long-name or 64-bit file size support to build on. So the port is the whole library, not a patch. The same change brings these items:

- the long-name table of R0.16 (`ffunicode.c`, code page 437)
- 64-bit offsets
- the newer partition and volume-detection rules

## The d2x changes, re-applied

`ff.c`, `ff.h`, `ffunicode.c` and `diskio.h` are R0.16 as released, plus three changes. Each change is marked `d2x` in `ff.c` and listed at its top:

- `check_fs()`: the driver takes a sector-0 signature of `0xAB55` (UStealth drives) as `0xAA55`.
- `find_volume()`: a FAT VBR in sector 0 is the volume, whatever partition the caller forces. A superfloppy drive mounts with any forced partition index, 0 to 3. GETPARTITION reports the index that the caller asked for. R0.08b did exactly this for every index: its `chk_mounted()` read the partition table only when sector 0 was not a FAT VBR. Stock R0.16 would fail an index above 0. `test_superfloppy_*` in `tests/host/fat/test_exfat.c` mounts each index.
- `ff.h`: `FATFS.win` is the first member, so it is 32-byte aligned for the disk driver's DMA. A compile-time check in `fat_wrapper.c` tests the offset.

Other changes are in the module's own files:

- `fat_wrapper.c` and `diskio.c` use the R0.16 API: `LBA_t`, `UINT` counts and `FILINFO` with long names. The directory walks share one `FILINFO`. Disk reads use chunks of 255 sectors.
- `get_fattime()` returns 1980-01-01 00:00 (`0x00210000`) instead of 0. A value of 0 is not a valid date in exFAT.
- `ffconf.h` is a new file. It sets these options:
  - code page 437
  - long names with static working buffers (`FF_USE_LFN 1`)
  - `FF_FS_TINY`
  - `FF_FS_EXFAT 1`
  - two volumes
  - multi-partition
  - no `f_mkfs`
  - no `f_expand`

  The static buffers are 512 bytes of name and 608 bytes of exFAT directory scratchpad in `.bss`. The module is single-threaded, so one set is enough. `f_close` cannot fail for lack of heap.

## divmod64.c

exFAT sizes and offsets are 64 bits. `ff.c` divides them by the sector and cluster size. GCC 4.5 on ARM does that through libgcc's `__aeabi_uldivmod`. That function calls `__gnu_uldivmod_helper`, which lives in `bpabi.o`. That object needs `__divdi3`, and with it the exception unwinder. This is 6.2 KB of code in a module with 20 KB.

`source/fat-module/divmod64.c` defines `__gnu_uldivmod_helper` (shift and subtract, with a fast path when both numbers fit 32 bits). So `bpabi.o` is never linked. Division by zero gives all ones as the quotient and the dividend as the remainder, as the ARM divide instruction would. FatFs never divides by zero.

Nothing in the module divides signed 64-bit numbers. If something starts to, the link fails on `__gnu_ldivmod_helper`, and that function needs adding. `tests/host/fat/test_divmod64.c` compares `divmod64.c` with the PC's own `/` and `%` on edge values, power-of-two values and 200000 random values.

## Sizes

Release build, measured from the ELF (`.init` + `.text` from the start of `exe`) and the RAM region:

| | R0.08b (develop dbf8c15) | R0.16, exFAT on |
| --- | --- | --- |
| exe region | 0x5000 (20480) | 0x6000 (24576) |
| exe used, release | 18032 | 23104 (1472 free) |
| exe used, `+dbg` | n/a | 23816 (760 free, with the division self-test) |
| ram region | 0x23000 | 0x22000 (origin 0x137bb000): 138848 of 139264 used (416 free). `+dbg` 139104 (160 free) |
| `FAT.app` | 20324 | 25152 release, 26120 `+dbg` |

exFAT itself added 5028 bytes of code (18532 to 23560 between the two exFAT commits). Moving the name buffers from the heap to static buffers (`FF_USE_LFN 1`) then took 456 bytes out.

`link.ld` moves 0x1000 from `ram` to `exe`. `exe` and `ram` still fill `0x137b5000` to `0x137dd000`, and the module ends where it ended. The split did not shrink the heap. A later change made the heap 1152 bytes smaller to pay for the static name buffers (see Risks).

The space from `0x137dd000` to `0x13800000` is not used. It is unverified whether IOS maps memory beyond the last module's end. REVIEW.md, the MEM2 mapping finding (line 125), says IOS maps MEM2 only as far as its modules reach. So growing past `0x137dd000` stays a decision for a Wii run. The next FAT change that adds code has to find the bytes elsewhere.

## Limits and behaviour differences

- **Drives over 2 TB** are not supported. Sector numbers are 32 bits in the disk layer (`FF_MIN_GPT` leaves GPT off).
- **`FAT_Seek`** refuses a position of 2 GB or more. `0x7FFFFFFF` is the most it can return as a positive `s32`. The file position stays. Sequential reads and writes carry on past 2 GB.
  - **This changes FAT32 too.** R0.08b did the seek to a position from 2 GB up to 4 GB (a 32-bit offset). It returned the position as a negative `s32`. The position moved, but the return value looked like an error. Now the seek fails and the position stays.
  - A program that seeks inside a file of 2 GB or more on FAT32 and ignores the return value used to work. It reads the position back some other way. Now it stays where it was.
- **A failed `FAT_Close`.** The name buffers are static, so a close no longer fails for lack of heap. Suppose `f_close` still fails for a reason other than a disk or mount error (the directory entry could not be written). Then `FAT_Close` keeps the `FIL` and returns an error, so a later close can retry. On a disk or mount error it frees the `FIL` as before. It is not known whether IOS keeps the caller's descriptor after an error reply. If not, one `FIL` leaks per such failure.
- **A directory read error** (`f_readdir` failing) now fails READDIR, DELETEDIR and GETUSAGE with `FS_EFATAL`. It used to look like the end of the directory.
- **Sizes and positions saturate at `0xFFFFFFFF`** in the IPC structures (`stats`, `fstats`) for exFAT files of 4 GB or more. `GETUSAGE` adds up the real sizes in 64 bits.
- **Names outside code page 437.** On exFAT, a name with characters outside CP437 lists as `?` for the whole name. exFAT has no short name to fall back on. On FAT, the name lists as the short name (`NAME~1.TXT`), as before.
- **A FAT boot sector with a wrong `0x55AA` signature still mounts.** This is the early-DOS rule of FatFs R0.16. exFAT and MBR need the signature. `0xAB55` is also accepted.
- **`DELETEDIR`** empties a directory and keeps it. The R0.08b module did the same (`__FAT_DeleteDir` deletes the entries, never the directory itself). The host tests check it.
- **FAT12/16 are chosen by volume size**, as FatFs does. They are not chosen by the cluster count that a formatter wrote. The module never formats.
- **Time stamps** of files that the module creates or changes are 1980-01-01 00:00. The module has no clock.

## A second big file after deleting a first (investigated 2026-11-10)

The test used the 6 GB sparse RAM disk of `tests/host/fat/test_exfat.c`. A 5 GB exFAT file was deleted. Then `f_expand` of a second 5 GB file returned `FR_DENIED`. A 1 GB file worked. Result:

- **The free space is right.** `f_getfree` gives the same number (6441500672 bytes) in each of these cases:
  - with the cached count, and with the count dropped and rescanned from the bitmap
  - before the first file, and after the delete
  - after a second file is written and deleted
- **It is FatFs's `f_expand` search. It is not the harness and not the free count.** `find_bitmap()` starts at the end of the last allocation (`fs->last_clst`) and scans around the volume once. A free run that contains its starting cluster is cut in two. The scan sees the part before the start last, and the part after the start first. The two parts never join.
  - Deleting a file that `f_expand` allocated leaves `last_clst` at the file's last cluster. So the free block that used to be the file is exactly one cluster short for a file of the same size.
  - Fresh volumes: 3 GB, 5 GB and 6 GB minus 300 MB all expand. A second 3 GB after deleting a first 3 GB is denied. A second 5 GB is also denied.
  - 1 GB and 2 GB after the 5 GB delete work, because they fit in one of the two pieces.
- **The module does not call `f_expand`** (`FF_USE_EXPAND 0`). Only the host tests turn it on, to make a big file without writing it. FAT_Write allocates cluster by cluster. The test writes a second 5 GB file that way after the delete. (`f_lseek` past the end of a file opened for writing allocates the chain the same way.) The file fits. The free count drops by that much and comes back after the second delete.

So the module reports and reuses free space correctly after you delete a big exFAT file. The only thing seen is an upstream limit of the contiguous search. Nothing in the module reaches it.

## Wii test plan

None of this has run on a Wii. The host tests (`tools/build.sh test`) run the module's code on RAM disks. They do not run the disk driver on a real drive. They do not run IOS's mapping of the new `exe`/`ram` split. Run this plan on the dev Wii, with Monty at the console. A hang inside IOS cannot be recovered from a queue.

1. **IOS accepts the new split.** Install the cIOS with the new `FAT.app` in a spare slot and boot it. The `exe` region is 0x6000, `ram` starts at 0x137bb000, and the module still ends at 0x137dd000. It must reach the loader as before. The first `/dev/fat` call proves FAT is up.
2. **An exFAT USB drive**, formatted by Windows (a drive of 64 GB or more, so Windows offers exFAT). Put an emuNAND folder and a Nintendont game on it. Do these checks:
   - Mount partition indexes 0, 1, 2 and 3. Lay out the drive so that the exFAT partition is each of them in turn. Also mount a drive with no partition table (superfloppy).
   - emuNAND: start a title that creates a save. Read it back. Delete it. List the NAND folder (long names).
   - Nintendont: boot a game from the exFAT drive.
   - List a folder with long, accented and non-CP437 names. The non-CP437 names show as `?`.
3. **FAT32 drives are unchanged.** Do the same checks on a FAT32 USB drive and on the SD card, emuNAND included.
4. Use a file over 4 GB on the exFAT drive. It lists. It reads at the start and at the end. The loader reports a size saturated at 4 GB (not a crash).
5. Do not run anything here unattended. A stuck drive or a hung IOS needs a power cycle.

## Known issues (found in review, not fixed here)

- **`disk_status` never returns `STA_NOINIT`.** So FatFs does not notice a swapped SD card or USB drive. The old mount state (and cached window and FAT) stays until the loader unmounts and mounts again. R0.08b behaved the same.
- **GETUSAGE with `forFS` builds subdirectory paths from the unescaped name** (`__FAT_GetUsage`: `FAT_Unescape` edits `fno.fname` in place, then the name goes into `subdirpath`). A directory whose name had escaped characters opens under the wrong name. The call then returns an error or counts the wrong directory. The module of R0.08b has the same fault.
- **`DIR` objects are never closed** (`f_closedir` is not called). This is harmless while `FF_FS_LOCK` is 0, because a `DIR` holds no resource. If you turn the file lock on, add a close to every walk.
- **A +dbg build checks the 64-bit division at startup** (`__FAT_DivSelfTest`, main.c). It writes a `D` step event of the FAT module in the debug area. `a` is the number of wrong results (0 is right). `b` is 8. It has not run on a Wii.

## Risks

- 1472 bytes are free in `exe` and 416 in `ram` (`+dbg`: 760 and 160). Any later FAT change has to be size-neutral. A 1152-byte smaller heap pays for the static name buffers (1120 bytes in `.bss`). The `heapspace` in main.c is 0x6EE0 words. The heap is 113,536 bytes (was 114,688). It still serves the file objects, the `ReadDir` buffer and the disk driver's 16 KB bounce buffer.
- The whole library is new in a cIOS module that has only run on the host. The host RAM disks do not reach some exFAT code paths: timeouts and errors from a real drive, and a drive that you unplug mid-write. These paths are as untested as R0.08b's were. But the code is different.
- The `0x137dd000..0x13800000` gap stays unused until someone verifies IOS's mapping.
