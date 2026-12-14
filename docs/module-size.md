# Module size headroom

Sizes of the cIOS modules against their fixed regions, in date order. Each section says what changed, then gives the numbers. All sizes are in bytes. See also [CONTRIBUTING.md](../CONTRIBUTING.md), Conventions.

Sections:

- [Size work: unused code removed (2026-11-05)](#size-work-unused-code-removed-2026-11-05)
- [Baseline: the release build of develop (11.1.0-rc2)](#baseline-the-release-build-of-develop-1110-rc2)
- [EHCI with the USB recovery (2026-11-08)](#ehci-with-the-usb-recovery-2026-11-08)
- [EHCI with the recovery ladder, the doorbell wait and the start-up reset (2026-11-08)](#ehci-with-the-recovery-ladder-the-doorbell-wait-and-the-start-up-reset-2026-11-08)
- [USBS with bounded transfers (2026-11-08)](#usbs-with-bounded-transfers-2026-11-08)
- [MLOAD with the SD module loader (2026-11-10)](#mload-with-the-sd-module-loader-2026-11-10)
- [FAT with FatFs R0.16 and exFAT (2026-11-10)](#fat-with-fatfs-r016-and-exfat-2026-11-10)
- [Two USB ports (2026-11-10)](#two-usb-ports-2026-11-10)
- [All together (develop 2026-11-10)](#all-together-develop-2026-11-10)
- [FAT with cluster-run coalescing (2026-11-10)](#fat-with-cluster-run-coalescing-2026-11-10)
- [The mload timer fix and the SD response flush (2026-11-11)](#the-mload-timer-fix-and-the-sd-response-flush-2026-11-11)
- [The top USB socket at start (2026-12-09)](#the-top-usb-socket-at-start-2026-12-09)
- [memcpy and -fno-tree-loop-optimize (2026-12-13)](#memcpy-and--fno-tree-loop-optimize-2026-12-13)

## Size work: unused code removed (2026-11-05)

Every module is Thumb, `-Os`, `-ffunction-sections` and `--gc-sections` already, so no compiler flag was left to gain from. The gains came from code that was linked and never needed. The `exe` regions in each `link.ld` are fixed (the cIOS maps depend on them). Bytes are `.init` + `.text` from the region start, `+next` build (`SDIO_HIGH_SPEED`, see [bench.md](bench.md)).

| Module | Region | Used before | Free before | Used after | Free after |
| --- | --- | --- | --- | --- | --- |
| MLOAD | 0x2000 (8192) | 5716 | 2476 | 5400 | 2792 |
| FAT | 0x5000 (20480) | 18400 | 2080 | 18040 | 2440 |
| EHCI | 0x5000 (20480) | 16840 | 3640 | 16440 | 4040 |
| USBS | 0x3000 (12288) | 12272 | 16 | 11204 | 1084 |
| DIPP | 0x2000 (8192) | 6852 | 1340 | 6448 | 1744 |
| ES | 0x2000 (8192) | 3264 | 4928 | 2872 | 5320 |
| FFSP | 0x3000 (12288) | 7104 | 5184 | 6700 | 5588 |

SD high speed is now in every build, so the "after" column is the release build. Before 11.1.0-rc2 the plain release had none: 1436 free in USBS and 4392 in EHCI.

Three changes, none of which changes speed (the byte column is for USBS):

| Change | Bytes (USBS) | Why it does not change speed |
| --- | --- | --- |
| `cios-lib/syscalls.s`, `tools.s`: one section per stub (`.text.NAME`). `--gc-sections` now drops the stubs a module never calls. The whole file (55 stubs of 8 bytes) was one section. All modules link it. | -396 (MLOAD -316, FAT -360, EHCI -400, DIPP -404, ES -392, FFSP -404) | The same instructions remain. Only unused stubs go. No call path changes. |
| `libwbfs.c`: `wbfs_open_partition` divides through `wbfs_udiv`/`wbfs_sdiv` (`wbfs_div.c`, shift and subtract) instead of libgcc's `__udivsi3`/`__divsi3` (620 bytes) that nothing else in USBS needs. One shift replaces a division by the constant 0x8000. EHCI defines both with `/`, as it links the libgcc routines for `qtd_fill` and `USBStorage_Read/Write`. | -560 (EHCI +8 to +20) | It runs once per disc open (WBFS ioctl), never in a transfer. |
| USBS `usbstorage.c`: `__cycle` shares one `__data_phase` for the read and write chunk loops, and one recovery label for the four reset-and-retry exits. | -112 | The calls and their order per 16 KB piece are the same. The per-piece code is the one loop, and a flag picks the endpoint and the copy direction. |

Host tests added for the refactor (`tests/host/usbs`) cover two cases. One is a direct-buffer write that recovers from a STALL. The other is short data transfers (the module's residue paths) for a read and a write, bounce and direct. They pass on the old and the new `__cycle`. The tests already covered 16 KB chunking and bounce/direct both ways.

Not done:

- `-Os` is already on everywhere.
- Thumb is already on everywhere (only the syscall stubs, `start.s` and `.init` are ARM).
- There are no debug strings in release (`.rodata` is 196 bytes in the data region).
- The WBFS ioctls are live (USB Loader GX), so `wbfs.c` stays.

Next candidates if room is needed again: `sdio_Startup` (952 bytes, cold), and `wbfs_open_partition`'s reset-only branch (about 150 bytes, needs a compile-time switch in the shared lib).

## Baseline: the release build of develop (11.1.0-rc2)

This is the release build of `develop` (11.1.0-rc2, with the `/dev/mload` fix). The table gives the end of the loaded segment in each `exe` region, read from the ELFs.

| Module | Region | Used | Free |
| --- | --- | --- | --- |
| MLOAD | 8192 | 5456 | 2736 |
| FAT | 20480 | 18032 | 2448 |
| EHCI | 20480 | 16432 | 4048 |
| USBS | 12288 | 11196 | 1092 |
| DIPP | 8192 | 6448 | 1744 |
| ES | 8192 | 2872 | 5320 |
| FFSP | 12288 | 6700 | 5588 |

## EHCI with the USB recovery (2026-11-08)

The change is the dead-drive state and the PORTSC-based wait (REVIEW.md, EHCI item 11). The table gives the end of the loaded segment in the `exe` region (0x5000 = 20480), read from the ELFs.

| Build | Used | Free |
| --- | --- | --- |
| Release | 16968 | 3512 |
| `+dbg` | 18024 | 2456 |

The release build was 16432 (4048 free) before: +536 bytes.

## EHCI with the recovery ladder, the doorbell wait and the start-up reset (2026-11-08)

Same measure (`PT_LOAD` file size at 0x13780000 in `ehci-module.elf`).

| Build | Used | Free |
| --- | --- | --- |
| Release | 17864 | 2616 |
| `+dbg` | 19032 | 1448 |

Against the entry above: +896 bytes release, +1008 `+dbg`.

## USBS with bounded transfers (2026-11-08)

The change is bounded transfers in `usb2.c`.

| Build | Used | Free | Before (used, free) |
| --- | --- | --- | --- |
| Release | 11548 | 740 | 11196, 1092 |
| `+dbg` | 11932 | 356 | |

## MLOAD with the SD module loader (2026-11-10)

`sdload.c` (list parser, CRC32, ELF validator, the state machine) and its hook in `main.c` did not fit the 0x2000 `exe` region. The link stopped with ``section `.text' will not fit in region `exe'``. As xerpi's mload-mod did, `exe` is now 0x3000 and `ram` starts at 0x136d3000 (same length 0x9000, ending at 0x136dc000, inside the unused gap before `exe_mem` at 0x13700000). `_start` and the IRQ9 vector stay at 0x136d0000 and 0x136d0010, so `ciosmaps.xml` is unchanged.

| Build | `exe` used (`.init` + `.text`) | Free of 12288 | `ram` end (`.bss`) | Free of 0x9000 |
| --- | --- | --- | --- | --- |
| Release, before (`develop`) | 5456 | 2736 of 8192 | about 0x136d9184 | about 7800 |
| Release | 9344 | 2944 | 0x136db284 | 3452 |
| `+dbg` | 12056 | 232 | 0x136db6f4 | 2316 |

The `+dbg` build fits, with 232 bytes to spare. If it must grow, the smallest region change is `exe` 0x3000 to 0x3400 and `ram` at 0x136d3400, length 0x8c00 (the IRQ9 vector stays at 0x136d0010). Each base needs a boot test before a release (`docs/mload.md`).

The loader (with the flag check, the ioctls and the one-shot timer steps) adds about 3900 bytes of code to the release build. It adds 4 KB of buffers to `.bss` (2 KB read buffer, 1 KB module head, the report and the list entries). It also adds 44 bytes of strings.

## FAT with FatFs R0.16 and exFAT (2026-11-10)

FatFs R0.16 and exFAT ([fatfs.md](fatfs.md)): the `exe` region grew from 0x5000 to 0x6000, and `ram` gave up the 0x1000 (the module still ends at 0x137dd000).

| Build | `exe` used | `exe` free | `ram` used | `ram` free |
| --- | --- | --- | --- | --- |
| Before | 18032 of 20480 | 2448 | | |
| Release | 23104 of 24576 | 1472 | 138848 of 139264 | 416 |
| `+dbg` | 23816 | 760 | | 160 |

exFAT is about 4.6 KB of that (static name buffers instead of heap ones saved 456 bytes of code). `divmod64.c` keeps libgcc's 6.2 KB `bpabi.o` out. `FAT.app` is 25152 bytes release (was 20324).

## Two USB ports (2026-11-10)

The change is the second USB port ([usb-ports.md](usb-ports.md)).

| Module | Release used (free) | `+dbg` used (free) |
| --- | --- | --- |
| EHCI | 19120 (1360) | 20424 (56) |
| USBS | 12108 (180) | 12252 (36) |
| DIPP | 6716 (1476) | 7760 (432) |

Three review fixes cost bytes: the second socket back to OHCI, the fd table that refuses a failed SET_PORT, and the UMS_INIT sender count. Together they cost EHCI +280 release / +272 `+dbg` and USBS +156 release.

## All together (develop 2026-11-10)

The change is the SD module loader, exFAT and two USB ports together, measured from the program headers.

| Module and region | Region size | Release used (free) | `+dbg` used (free) |
| --- | --- | --- | --- |
| FAT `exe` | 24576 | 23296 (1280) | 24008 (568) |
| FAT `ram` | 139264 | 138944 (320) | 139200 (64) |
| MLOAD `exe` | 12288 | 9376 (2912) | 12088 (200) |

The `+dbg` FAT `ram`, `+dbg` EHCI `exe` and `+dbg` USBS `exe` (64, 56 and 36 bytes free) are the tightest. Any growth there needs a region change first.

## FAT with cluster-run coalescing (2026-11-10)

The change is cluster-run coalescing in `f_read` and `f_write` ([sd-speed.md](sd-speed.md)). It adds +144 bytes to FAT `exe` over the previous section in both builds, and `ram` is unchanged. The last row is the cluster-run change merged onto develop with the SD response flush (2026-11-11).

| Build | `exe` used (free) of 24576 | `ram` used (free) of 139264 |
| --- | --- | --- |
| Release | 23440 (1136) | 138944 (320) |
| `+dbg` | 24152 (424) | 139200 (64) |
| Release, merged with the SD response flush | 23448 (1128) | |
| `+dbg`, merged with the SD response flush | 24160 (416) | |

## The mload timer fix and the SD response flush (2026-11-11)

The `sdio.c` fix (one more `os_sync_after_write` call per command, [sd-high-speed.md](sd-high-speed.md)) costs 8 bytes in each module that links `sdio.c`. The `sdload.c` timer fix (stop before restart) did not change MLOAD's size beyond that. The table is measured as above (program headers, `exe` in use), against `develop` 8b774f2 (the figures in the sections above).

| Module | Region | Release used (free) | `+dbg` used (free) |
| --- | --- | --- | --- |
| MLOAD | 12288 | 9384 (2904) | 12096 (192) |
| FAT | 24576 | 23304 (1272) | 24016 (560) |
| EHCI | 20480 | 19128 (1352) | 20432 (48) |
| USBS | 12288 | 12116 (172) | 12260 (28) |
| DIPP | 8192 | 6716 (1476) | 7760 (432) |
| ES | 8192 | 2872 (5320) | 2872 (5320) |
| FFSP | 12288 | 6716 (5572) | 6716 (5572) |

Before: MLOAD 9376 / 12088, FAT 23296 / 24008, EHCI 19120 / 20424, USBS 12108 (180) / 12252 (36). DIPP, ES and FFSP do not link `sdio.c`. The `ram` regions are unchanged except MLOAD `+dbg` and FAT, which did not move either (FAT 138944 / 139200 of 139264). USBS `+dbg` (28 free) and EHCI `+dbg` (48 free) are now the tightest. The next byte there needs a region change.

## The top USB socket at start (2026-12-09)

The change keeps EHCI root port 1 for a high-speed drive at start ([usb-ports.md](usb-ports.md), section 7.5). Measured from the program headers against the section above.

| Module | Region | Release used (free) | `+dbg` used (free) |
| --- | --- | --- | --- |
| EHCI | 20480 | 19464 (1016) | 20440 (40) |
| USBS | 12288 | 12120 (168) | 12260 (28) |

EHCI release grows by 336 bytes: the boot check `ehci_keep_storage_port()` and the default port. `+dbg` leaves both out and releases the socket at start as before (+8 bytes): 288 bytes over its region with them in. EHCI `+dbg` (40 free) and USBS `+dbg` (28 free) stay the tightest.

## memcpy and -fno-tree-loop-optimize (2026-12-13)

Two changes, both without a change in speed that matters, against develop 54e1c7b. Measured as above (program headers, `exe` in use; `tools/build.sh`, devkitARM r32).

| Change | Bytes | Why |
| --- | --- | --- |
| `cios-lib/libc.c` `memcpy`: the aligned bulk loop is one `ldmia`/`stmia` loop over four registers (r2-r5), 16 bytes a round, then single words. It was an unrolled C loop of 32 and of 16 bytes. The byte tail with the MEM1 read-modify-write is unchanged. | -136 in each of MLOAD, FAT, EHCI, USBS, DIPP and FFSP (-816); ES does not link `memcpy` | The same words move in the same order. Only the unrolling is gone: 4 words a round instead of 8. |
| `-fno-tree-loop-optimize` in every module's and cios-lib's `CFLAGS` | -616 on top of the memcpy change (-952 alone on develop, from an earlier survey: the two overlap) | Found by trying the `-fno-tree-*` flags one at a time; which loops it changes was not looked into. No source changes. |
| `sdl_load_step` in `mload-module/sdload.c` split into `sdl_load_open`, `sdl_load_pass1` and `sdl_load_pass2` (readability) | MLOAD -12 | The same steps in the same order. |

`tests/host/cioslib/test_libc.c` runs `memcpy` over all alignments of both pointers, lengths 0 to 70 and up to 300, in plain and MEM1 mode, against a model of the copy that includes the bytes around the destination. The ARM `ldmia`/`stmia` pair is replaced there by a C copy of the same four words (`D2X_COPY16`), so the instructions themselves run only on a Wii.

Release, end of the `exe` segment (free in the last column):

| Module | Region | Before | After memcpy | After flag too | Final | Free | Change |
| --- | --- | --- | --- | --- | --- | --- | --- |
| MLOAD | 12288 | 9384 | 9248 | 9216 | 9204 | 3084 | -180 |
| FAT | 24576 | 23448 | 23312 | 23208 | 23208 | 1368 | -240 |
| EHCI | 20480 | 19464 | 19328 | 19208 | 19208 | 1272 | -256 |
| USBS | 12288 | 12120 | 11984 | 11800 | 11800 | 488 | -320 |
| DIPP | 8192 | 6716 | 6580 | 6492 | 6492 | 1700 | -224 |
| ES | 8192 | 2872 | 2872 | 2852 | 2852 | 5340 | -20 |
| FFSP | 12288 | 6716 | 6580 | 6512 | 6512 | 5776 | -204 |

The sum is -1444. The `+dbg` build (`D2X_VARIANT=dbg EXTRA_CFLAGS=-DD2X_DEBUG`), before and after:

| Module | Region | Before (free) | After (free) | Change |
| --- | --- | --- | --- | --- |
| MLOAD | 12288 | 12096 (192) | 11932 (356) | -164 |
| FAT | 24576 | 24160 (416) | 23928 (648) | -232 |
| EHCI | 20480 | 20440 (40) | 20192 (288) | -248 |
| USBS | 12288 | 12260 (28) | 11940 (348) | -320 |
| DIPP | 8192 | 7760 (432) | 7536 (656) | -224 |
| ES | 8192 | 2872 (5320) | 2852 (5340) | -20 |
| FFSP | 12288 | 6716 (5572) | 6512 (5776) | -204 |

The two tightest `+dbg` modules, EHCI (40 free) and USBS (28 free), have room again: 288 and 348 bytes. The `ram` regions did not change. The comment passes in this change (`libc.c`, `usb.c`, `usb2.h`, the patch constants of `es-plugin`, `dip-plugin` and `mload-module`) leave the code the same size. Not done: `-flto` (fails on devkitARM r32), and FAT through `sdhc_server`.

On a Wii (lrwii, 2026-12-13): the release build of c426a08 went into slot 253 (base 58, revision 21011) with the `--auto` installer, replacing the `+sdsp` build (backup: `ios-backups/lrwii-presize-253-20261213`, iosdump job 20261213-203647-aa17c0; install job 20261213-213554-4c943f, `OK slot 253`). Read-only afterwards: sdbench 64-sector reads 6.22 MB/s (6.25 before), 0 failed, its CRC matches itself after the fallback; umsbench r1 3290 us, r64 4051 us (4001 before), 0 failed, 0 changed (jobs 20261213-213723-cc6aa8 and 20261213-213823-5047ad). Speed is unchanged. The CRC of the first 32 MB of the card follows what is written to the card (7e5df31c before my files were copied, 98ce6b41 and 133eefa6 after), not the build.
