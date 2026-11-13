# MLOAD and the SD module loader

MLOAD is the cIOS module that lets a loader put its own code into IOS while it runs. This page covers these topics:

- how MLOAD works
- what the SD module loader adds (`source/mload-module/sdload.c`)
- where a module must live
- what a bad list or module can do
- how to test it on a Wii

Path:line references are to this repository unless the text names a project. Checked with the host tests (`tests/host/mloadsd`, 59 checks, including the real test module) and the builds. Nothing here has run on a Wii yet.

## How mload works

- **Start.** IOS loads each module as an ELF content. `data/ciosmaps.xml:41` patches the kernel's IRQ9 vector to `0x136D0011` (per base), so MLOAD's code is the handler. MLOAD is content `0x23`. In `source/mload-module/start.s:36-62`, `_start` calls `main()`, and IRQ9 goes to `__MLoad_System`.
- **`main()`** (`source/mload-module/main.c`) does these steps:
  1. It raises software IRQ 9. This detects and patches the DIP, ES, FFS and IOP modules.
  2. It runs `__MLoad_Initialize`: an `0x4000`-byte heap, the timer subsystem, an 8-message queue and the device `/dev/mload`.
  3. It loops on the queue.
- **Memory** (`source/mload-module/link.ld`):
  - Code ("exe") is at `0x136D0000`, `0x3000` long.
  - Data and bss ("ram") are at `0x136D3000`, `0x9000` long.
  - `exe_mem` is a 512 KB area at `0x13700000` (to `0x13780000`). It is the only region that MLOAD's process owns.
  - The neighbours of `exe_mem` are: EHCI `0x13780000`, FAT `0x137B5000`, DIPP `0x13800000`, FFSP `0x13843000` and ES `0x13849000`.
  - IOS maps MEM2 only as far as the modules reach, so a new fixed address needs a mapping (`REVIEW.md:125`, `dbg.c` `__Dbg_MapArea`).
  - The exe region grew from `0x2000` to `0x3000` for the loader. `ram` moved up with it (`0x136D3000`, still `0x9000` long, ending at `0x136DC000`). `docs/module-size.md` has the sizes.
- **Commands on `/dev/mload`** (`module.h`, `main.c`). The commands are:
  - `0x4D4C4401` GET_IOS_INFO
  - `02` version
  - `80` LOAD_ELF
  - `81` RUN_ELF
  - `82` RUN_THREAD
  - `84` STOP_THREAD
  - `85` CONTINUE_THREAD
  - `90` GET_LOAD_BASE
  - `91` MEMSET
  - `D0` SET_LOG_MODE
  - `D1` GET_LOG_BUFFER
  - `E0` SET_STEALTH_MODE
  - the two SD loader commands `F0` GET_SD_REPORT and `F1` SD_LOAD

  Any other command answers `IPC_ENOENT` (-6). `IOS_READ`, `IOS_WRITE` and `IOS_SEEK` are raw PPC access to IOS memory at the seeked offset. The `0xcc` software interrupt (`swi.c:101-248`) does these things:
  - It adds handlers and copies memory.
  - It reads and writes any register. Call `3` reads any register, and the loader uses it for HW_TIMER.
  - It calls a function in supervisor mode (`16`).
  - It manages thread rights and the LED.
- **ELF format.** `Elf_Load` copies each `PT_LOAD`. It reads a `PT_NOTE` table of type 4 with these entries: `0x9` entry, `0x7D` priority, `0x7E` stack size, `0x7F` stack top. `stripios` (`stripios_src/main.cpp:196-300`) writes `PHDR`, `NOTE` and `LOAD` for the table, then the original segments. The segment at the strip address gets `filesz` 1. A module's ident words are `0x7F454C46`, `0x01020161` and `0x01000000`.
- **How loaders use it** (USB Loader GX, `source/mload/mload.c`):
  1. Open `/dev/mload` with retries.
  2. Write the ELF to the load base (`MEMSET`, seek, write).
  3. Send `RUN_THREAD`.
  4. Send `GET_LOAD_BASE`.

  Only the old Waninkoko mload also hooked ES ioctlv.
- **Stealth** (`cios-lib/stealth.c`, `swi.c:186-202`) is on by default. The ES plugin sets `running_title` (`es-plugin/plugin.c:403`). While a title runs, `IOS_OPEN` of `/dev/mload` answers `IPC_ENOENT` (`main.c:325`). A descriptor that is already open still works. The FFS plugin's IOP hook (`ffs-plugin/iop.c:111-130`) blocks opens of `fat...` and `$...` while a title runs. It blocks them for a thread without `TID_RIGHTS_OPEN_FAT` (`tid.c`, at most 8 threads). At cIOS start `running_title` is 0.
- **FAT module** (`fat-module/main.c`): `os_open("fat", 0)` is 0 once the module is up.
  - Ioctlv `0xF0` mounts the SD card. It takes an optional `s32` partition in vector 0 (default -1).
  - Ioctlv `0xF1` unmounts and shuts the card down.
  - `os_open("fat/d2x/x")` is a path on drive 0 (the SD card). IOS paths are shorter than 64 bytes.
  - The FAT thread runs at priority `0x62` and MLOAD at `0x79`.
  - A mount with no card fails fast (`sdio.c:543`, bounded 10 ms retries).
- **Clock.** HW_TIMER `0x0D800010` ticks about 1898 per ms. It wraps in about 37 minutes. Compare it as a signed difference (`usb-module/usbstorage.c:121-142`).
- **Limits of cios-lib.** There is no SHA-1 or SHA-256. `Timer_Sleep` has one static queue and timer, so only one thread may sleep at a time. The loader uses its own timer.

## The SD loader as built

MLOAD can read a list from the SD card and start each module that the list names in its own thread. It does this only when told to, in one of two modes. Without either mode, MLOAD makes no SD, FAT or card call at all.

| Mode | `report.mode` | Who starts it | When to use it |
| --- | --- | --- | --- |
| `MLOAD_SD_LOAD` | 2 | a loader app, through `/dev/mload`, when the app is ready for the SD card | **The normal way.** The app owns the moment, so nothing else is using the card. |
| Auto | 1 | MLOAD itself at cIOS start, when the NAND flag file exists | Only for a console set up for it. An app on such a console **must call `MLOAD_GET_SD_REPORT` before its own SD initialisation** (the call waits for the run to end). |
| none | 0 | nobody | the default: no flag, no call |

**Why no SD access at boot by default.** A review found a fault. The loader unmounts and resets the card at the end of a run. Suppose the loader starts at cIOS start with no flag. Then the reset can land under a PPC SD session that began in the meantime (libogc's `__io_wiisd`, a loader's own FAT). So the default does nothing at boot, and the one caller that knows the card is free decides. This is also the reason for the auto-mode rule above.

**The flag file.** The flag file is `/shared2/d2x/mload.cfg` on the NAND. `SdLoad_Boot` reads it through the IOS file system (`SDL_FLAG_PATH`), never from the SD card. The content does not matter. Only the existence of the file matters. `report.flag` holds the open result:

- 0: found
- -106: none
- -102: refused
- -6: the file system was not registered yet

None of these caveats is verified on a Wii:

- `/shared2` is world read and write, and it survives an IOS reload. A homebrew app can create the file without UID 0 (`tests/wii/mloadsd --mkflag` creates it rw-rw-rw- the way `cios-lib/isfs.c:92-94` does). It is **not known** whether MLOAD's own UID may open it. A -102 in `flag` means it may not.
- The IOS file system must be registered when MLOAD starts. If it is not, `flag` is -6 and there is no retry. Auto mode does not run.
- Prior art: the DIP, ES and FFS plugins read `/sys/*.cfg` files.

If the one-shot timer cannot be created, the state stays `IDLE` with error `SDL_E_TIMER` (-7). `MLOAD_SD_LOAD` still works.

**Files**

| Path on the card | What |
| --- | --- |
| `sd:/d2x/mload.txt` | the list |
| `sd:/d2x/mload/<name>` | a module: a stripios-made ELF |

**List format.** Each line is one entry: `name` or `name crc32=XXXXXXXX`. The CRC is 8 hex digits and covers the whole file. A `#` starts a comment line. The loader accepts all of these:

- LF or CRLF line ends
- a UTF-8 BOM
- spaces and tabs
- a last line without a newline

A name is 1 to 31 characters of `A-Z a-z 0-9 . _ -`, with no leading dot. A name has no `/` and no `..`.

**Limits** (`sdload.h`)

| Limit | Value |
| --- | --- |
| list size read | 2048 bytes. A partial last line is dropped when the list fills the buffer. |
| modules | 8. The loader counts further lines as skipped (`SDL_R_LIMIT`). |
| IOS path | `fat/d2x/mload/<name>`, 46 bytes at most |
| whole run | 5 s (`SDL_DEADLINE_MS`), measured with HW_TIMER and checked before each step and each read chunk |
| program headers | 12 |

**Commands.** Both commands are on `/dev/mload`. They are ioctlv with the output in vector 0. The input length (`inlen`) is 0 and `iolen` is at least 1. The buffer is at least `sizeof(sdl_report)` = 392 bytes. Anything else answers `IPC_EINVAL`.

| Command | Value | Returns |
| --- | --- | --- |
| `MLOAD_GET_SD_REPORT` | `0x4D4C44F0` | 0 and the report. If an auto-mode run is still going, the command first finishes it (bounded 5 s). It starts nothing. |
| `MLOAD_SD_LOAD` | `0x4D4C44F1` | 0: the run happened now, synchronously (`mode` 2), and the report is filled. `SDL_ALREADY` (1): the run happened before (either mode). Nothing loads again and the report is the old one. |

**State machine.** The states run in this order:

1. `WAIT_FAT` polls `os_open("fat")`.
2. `MOUNT` sends `0xF0` with partition -1 and makes 3 tries.
3. `LIST` makes one 2048-byte read.
4. `LOAD` loads one module per step, in phases OPEN, PASS1 and PASS2.
5. `DONE` unmounts (`0xF1`), closes the FAT descriptor and destroys the timer.

The run stops with `SDL_E_TITLE` if a title is running, at any step.

Auto mode drives the steps from a one-shot timer. The end of each step re-arms the timer: 20 ms (`SDL_TICK_US`) while it waits for the FAT module, and 1 ms (`SDL_STEP_US`) otherwise. Each step reads at most one 2 KB chunk, so MLOAD's message loop stays responsive.

**A fired one-shot timer needs `os_stop_timer` before `os_restart_timer`.** A restart alone returns 0 and never sends another message (measured on lrwii 247). The first loader had no stop. Its run sat in `MOUNT` until the PPC's `MLOAD_GET_SD_REPORT` arrived (4.5 to 13 s after boot, because the app starts its network first). Then the run ended with `TIMEOUT` (-5) from the deadline that counts from MLOAD start. `SdLoad_Tick` now stops the timer, then restarts it, at every re-arm. The host test's timer model arms nothing on a restart of a fired, unstopped timer.

The timer message is the constant `SDL_COOKIE` (`0x53444C44`). IPC message pointers are always mapped addresses, so the cookie cannot collide with one. `MLOAD_SD_LOAD` runs the same steps in the caller's request. It polls the FAT module with `Timer_Sleep` (20 ms).

**BUSY.** Suppose the PPC writes to the module area while an auto-mode run is going. The writes are `IOS_WRITE`, `MEMSET`, `LOAD_ELF`, `RUN_ELF` and `RUN_THREAD`. Then the run first ends with `SDL_E_BUSY` (-8) (`SdLoad_PpcRequest`). So half a load never overwrites a loader's own ELF.

**Per module.** Nothing in `exe_mem` is touched until the whole file has passed the checks.

1. Pass 1 reads the file in 2 KB chunks for its size and CRC32. It keeps the first 1 KB.
2. The validator checks these items:
   - the ident words, `phentsize` 32, and 1 to 12 program headers
   - the NOTE table, with the entries `0x9`, `0xB`, `0x7D`, `0x7E` and `0x7F` all present (**`0xB` is required**)
   - every `PT_LOAD` is inside `[exe_mem, exe_mem + 512 KB)` without overflow, with `filesz <= memsz`. The file holds every segment. A segment with vaddr 0 or memsz 0 is skipped, as `Elf_Load` does.
   - **ALIGN**: each `PT_LOAD`'s vaddr and memsz are multiples of 32, else `SDL_R_ALIGN` (-19)
   - no overlap with the module's own other segments or an earlier module's box
   - **the entry (bit 0 masked) and the stack range each lie inside one `PT_LOAD`**, not just the bounding box
   - priority `0 < prio <= 0x79`
3. Pass 2 does these steps:
   1. It zeroes the segments and copies them.
   2. It syncs the cache (`os_sync_after_write`).
   3. It invalidates the instruction cache through `Swi_CallFunc`.
   4. It starts the thread with `Elf_RunThread(entry, arg 0xB, stack, size, prio)`.

The loader records a failed module and skips it. The next module still loads. The box of a module whose thread failed to start stays recorded, so a later module cannot overwrite it.

**Report** (layout v1, 392 bytes). All fields are 32 bits, big endian:

- `magic 'SDML' (0x53444D4C)`
- `version 1`
- `state`
- `error`
- `count`
- `loaded`
- `skipped`
- `elapsed_ms`
- `mode` (0 none, 1 auto, 2 ioctl)
- `flag` (the flag file's open result at start)
- 8 entries of `char name[32]`, `s32 result`, `s32 detail` (the thread id on success, the raw code on failure), `u32 size`

That is 40 header bytes and 8 x 44. `MLOAD_VER` and `MLOAD_SUBVER` are unchanged. The check app asserts the size at build time.

Error codes. Overall (`error`):

| Code | Value | Meaning |
| --- | --- | --- |
| `SDL_E_NOFAT` | -1 | no FAT module in 5 s |
| `MOUNT` | -2 | no card or no FAT volume |
| `NOLIST` | -3 | |
| `LISTIO` | -4 | |
| `TIMEOUT` | -5 | |
| `TITLE` | -6 | |
| `TIMER` | -7 | |
| `BUSY` | -8 | |

A missing list is an error code, not a fault. A console without the files just boots as before. Per module (`result`):

| Code | Value | Meaning |
| --- | --- | --- |
| `NAME` | -10 | |
| `OPEN` | -11 | |
| `READ` | -12 | |
| `ELF` | -13 | |
| `RANGE` | -14 | |
| `CRC` | -15 | |
| `THREAD` | -16 | |
| `LIMIT` | -17 | |
| `NOTRUN` | -18 | the run ended first |
| `ALIGN` | -19 | |

**Timing and cost.**

- No card takes about 3 ticks, about 60 ms. This is a host-simulated count. It is the fast path of `sdio.c:543`.
- No FAT module at all costs the whole 5 s and ends with `NOFAT`.
- Measured on lrwii slot 247 (base 57, auto mode, one module, trace build):
  - The FAT module is found 22 ms after MLOAD starts.
  - The mount takes 100 ms.
  - The list read takes 15 ms.
  - The module takes 22 ms.
  - The run ends 169 ms after MLOAD start (`elapsed_ms` 169).
- The ioctl mode (`MLOAD_SD_LOAD`) took 132 ms (mount 91 ms, list 14 ms).
- The check app prints `elapsed_ms`.
- A loader that reloads IOS often and calls `MLOAD_SD_LOAD` each time pays this cost each time.

**Known limits**

- A single blocking FAT call can run past the 5 s budget (a slow card, a read that stalls). The loader checks the deadline between calls, not inside them.
- `MLOAD_SD_LOAD` is synchronous: the caller waits for the whole run. An asynchronous IPC form is a later option.
- SD modules must not overlap what an app loads into `exe_mem` itself. This is **not enforced**. The validator knows only the SD modules. So a loader that writes its ELF to the load base after an SD load can overwrite an SD module.

**Sizes** (release, `-Werror`):

- Release: code 9344 of 12288 bytes (2944 free). `.bss` ends at `0x136DB284` (3452 free).
- `+dbg`: code 12056 (232 free). `.bss` ends at `0x136DB6F4` (2316 free).

The `+dbg` build has very little room left. If it needs more room, the smallest region change is exe `0x3000` to `0x3400`, with `ram` at `0x136D3400` and length `0x8C00`. The IRQ9 vector stays at `0x136D0010`. `docs/module-size.md` has the table.

## Where an SD module must be linked

Link it high in `exe_mem`, for example at `0x13760000` (the test module does). Other loaders also load ELFs at the load base `0x13700000` (USB Loader GX asks `MLOAD_GET_LOAD_BASE`). They overwrite a module that sits at the bottom of the area. The validator refuses any segment outside `0x13700000` to `0x13780000`. It also refuses any overlap with an earlier module. The area ends before the EHCI module at `0x13780000`. A module's memory is part of the ELF's program headers, so no new MEM2 mapping is needed (`REVIEW.md:125`).

**The `link.ld` note.** MLOAD's own `ram` region ends at `0x136DC000`. IOS maps MEM2 only as far as the modules reach. So every base needs a boot test before a release. A base whose maps do not cover the new end faults. `0x136DB000` to `0x136DBFFF` is the last page of `ram`. Nothing else may use it.

## FAT rights

A module's thread gets no FAT rights. At cIOS start `running_title` is 0, so the FFS hook lets MLOAD open `fat` (`ffs-plugin/iop.c:111`). A module that needs FAT later must ask for it with `Swi_AddThreadRights(tid, TID_RIGHTS_OPEN_FAT)` (`cios-lib/swi_mload.h:42`). The tid table holds 8 threads.

## Security

- **The list is integrity only.** `crc32=` catches a damaged or swapped file. It does not stop an attacker. Anyone who can write the SD card can change the module and the CRC in the list. Tell users this. A module on the card runs as IOS code with full access to the console, including the NAND.
- **A bad module can crash IOS.** The validator and the CRC reduce accidents. A module cannot write outside the area or over another module. But a valid ELF can still do anything once its thread runs.
- **Never load from a path that a title can name.** The loader reads fixed paths and runs only when asked. It runs by `MLOAD_SD_LOAD`, or at cIOS start by the NAND flag. It aborts when a title is running (`running_title`), and `/dev/mload` cannot be opened then (stealth). Do not add a command that loads a module from a path that a game or a channel supplies.
- **No SD access by default.** Without the flag and without a call, MLOAD touches neither the card nor the FAT module. The flag lives on the NAND, not on the card, so a card alone cannot turn auto mode on. Whoever can write `/shared2` (any homebrew app) can set or clear the flag. That only changes when the loader runs. It does not change what the loader loads.
- **`MLOAD_SD_LOAD` is open to anything that can open `/dev/mload`**, as `LOAD_ELF` already is. So it adds no new right. It loads only the list and modules that the card holds.
- **NAND keeps the boot-critical modules**: EHCI, USBS, FAT, DIPP, ES, FFSP and MLOAD. The SD card holds optional, loader-specific or experimental modules.
- **Phase 2 (not built): a signed list.** The plan has these parts:
  - a SHA-256 of each module in the list
  - the list signed
  - the public key and the check in a separate small NAND module (about 10 to 20 KB, because cios-lib has no hash)
  - a switch that makes the cIOS refuse an unsigned list

  The unsigned form stays the default until then. BootMii-reborn's `menu/app/sha1.c` and MINI's hardware SHA engine are candidates for code to study (below). It is unverified whether IOS offers `/dev/sha` here.

## Compared with xerpi's mload-mod

xerpi/mload-mod (af55770) does the same job with `sd:/mload/mload.txt` (`source/main.c:296-369`, `elf.c:115-228`). It works like this:

- It reads `fat/mload/mload.txt`.
- It loads with `Elf_LoadFromSD` in MLOAD's main thread on a 20 ms timer message.
- It retries the mount 5 times (about 100 ms).
- It grants `TID_RIGHTS_OPEN_FAT` to the thread.
- It unmounts afterwards.

Our loader uses the same timer idea. Differences, from reading its source:

| xerpi | here |
| --- | --- |
| a 2048-byte buffer without a length check | the list read is bounded and a partial last line is dropped |
| the last line without a newline is skipped, and CRLF is not accepted | both accepted |
| unbounded `strcat` for the path | names checked, path built into a 64-byte buffer |
| `PT_LOAD` addresses not range-checked: writes anywhere in IOS memory | every segment inside the module area, no overlap, before anything is written |
| no per-module result, no way to ask | `MLOAD_GET_SD_REPORT` |
| no overall deadline | 5 s |
| still has the old `IOS_READ` fall-through (`REVIEW.md:138`) | fixed here |
| its `MLOAD_GET_LOG_BUFFER_AND_EMPTY` needs the debug buffer, off by default | the report needs nothing |

The paths differ on purpose: `sd:/d2x/mload.txt` is our namespace. Our loader does not read a card prepared for xerpi's build.

## BootMii-reborn: what applies

This section is read only, from `bootmii-reborn` (2026-11-10). MINI runs on bare Starlet with direct SDHC registers. d2x goes through IOS's `/dev/sdio`. So the two share no driver code, only ideas.

- **License.** The README says GPL-2.0-or-later. The headers of `diskio.c`, `sha1.c` and `log.c` say GPL-2.0 only. `sdhc.c` is OpenBSD ISC. Copying into this GPL-3.0 project needs a check of the "or later" (our own files can be relicensed).
- **SD start-up.** Identify at 400 kHz with a 2 ms settle. Check and switch to high speed with CMD6. After a failed multi-block transfer, send CMD12, drop to 25 MHz 1-bit and retry once (`starlet/sdmmc.c:149-182`). d2x 11.1.0 already has a high-speed fallback (`docs/sd-high-speed.md`).
- **SD speed gap, a follow-up.** BootMii-reborn reads 17.9 MB/s at 50 MHz (`release-notes.md:66-69`). d2x through IOS measured 6.27 MB/s with 64-sector calls on lrwii. The clock is not the difference. Look at the transfer size and the DMA path in `cios-lib/sdio.c`. This matters for the loader only a little (modules are small). It matters a lot for everything else on the card.
- **ELF loading.** BootMii's `loader/main.c:325-428` reads the whole ELF into RAM and checks the header. It falls back to boot2 with an `sd_fail` code. MINI's `powerpc_elf.c` checks while it streams, with no overflow guard and no `filesz <= memsz` check. The design here checks everything before it touches `exe_mem`.
- **Integrity.** `menu/app/sha1.c` is a small software SHA-1. MINI also has a hardware SHA engine. Both are candidates for the phase-2 signed list.
- **Logging.** BootMii-reborn writes `[%6u ms] text` lines in a fixed buffer with a `[log full]` marker and a per-boot header (`menu/storage/log.c:90-110,189`). The SD report could grow into this shape.
- **Deadlines everywhere.** It uses 5 s on IPC, HW_TIMER deadlines (`loader/gecko.c:26-36`) and a quick no-card path (`diskio.c:25-26`). This is the same approach as the 5 s budget here.

## The test module and the check app

- `tools/build.sh testmod` builds `build/mloadtest.elf`. Its source is `tests/wii/mloadsd/testmod`: `start.s` with the module table, `link.ld` at `0x13760000`, and `main.c`. The file is 332 bytes with `stripios` applied and needs `0x1180` bytes of memory. The thread registers `/dev/mloadtest`, answers ioctl 1 with `0x4D4C5453` ('MLTS') and logs through `svc_write`. It touches no hardware.
- `tests/host/mloadsd/test_sdload.c` loads that file through the validator and the loader when `build/mloadtest.elf` exists. The `MLOADTEST_ELF` variable overrides the path. Otherwise the test says it skipped.
- `tests/wii/mloadsd` (`make -C tests/wii/mloadsd`) is the PPC check app. It does these steps:
  1. It reloads to the cIOS (`--ios=N`).
  2. It calls `MLOAD_SD_LOAD` (0 = ran now, 1 = had run before).
  3. It prints the report with its `mode` and `flag`.
  4. It opens `/dev/mloadtest` and calls ioctl 1.
  5. It prints everything on the TV and saves `sd:/mloadsd.txt`.

  Its last line is `RESULT ok ...` or `RESULT fail ...`. These options change its run:
  - `--expect=none` passes only when no module started and `/dev/mloadtest` does not exist.
  - `--auto` calls `MLOAD_GET_SD_REPORT` first, before any SD use of the app, and expects `mode 1`.
  - `--mkflag` and `--rmflag` create or remove `/shared2/d2x/mload.cfg` and exit. These are **NAND writes, only with the owner's OK**. `--help` marks them so.

## Testing on a Wii (attended)

You need Monty at the console, a cIOS slot that nobody uses, and his OK for the install. Nothing here is unattended. A module that hangs IOS cannot be recovered without a power cycle (and the BootMii menu after it).

1. Build with `tools/build.sh` (release). Build the test module with `tools/build.sh testmod`. Build the check app with `make -C tests/wii/mloadsd`.
2. With Monty's OK, install this build in a spare slot (not `lrwii`'s 249) with `tests/wii/install_cios.py`, as a queued job pinned to the dev Wii. Read the slot back with `umsbench --slots` or the check app's identity line. The version string must name this build.
3. On the SD card, make `sd:/d2x/mload/`. Copy `build/mloadtest.elf` there as `mloadtest`. Write `sd:/d2x/mload.txt`:

   ```
   # d2x mload test
   mloadtest crc32=XXXXXXXX
   ```

   Take the CRC from `python -c "import zlib;print('%08X' % zlib.crc32(open('build/mloadtest.elf','rb').read()))"`. Put the files there with `hbc.py put`.
4. **Without the flag (the normal way).** Run `hbc.py run tests/wii/mloadsd/mloadsd.dol --ios=N` (N is the spare slot). The app calls `MLOAD_SD_LOAD`.
5. **A pass** looks like this:
   - The identity line names the build.
   - `MLOAD_SD_LOAD = 0`.
   - `report v1: mode 2, flag -106, state 5, error 0 (none), 1 listed, 1 started, 0 skipped, <ms> ms`.
   - The entry is `mloadtest 0 (started), thread <id>, 332 bytes`.
   - `open /dev/mloadtest = <fd>; ioctl 1 = 0x4D4C5453`.
   - The last line is `RESULT ok 1 started ...`.

   Note the `elapsed_ms`. It is the cost of the loader on this card, the number this page lacks. Before the run, nothing must have touched the card. `flag -106` and `mode 2` show the loader did not run at start.
6. **With the flag (auto mode).** Do this only with Monty's OK, because it writes the NAND.
   1. Run `mloadsd.dol --mkflag --ios=N`. It creates `/shared2/d2x/mload.cfg`, rw-rw-rw-, and prints `RESULT ok flag created`.
   2. Reload to the cIOS (a plain run of the check app does that).
   3. Run `mloadsd.dol --auto --ios=N`.
   4. Pass: `MLOAD_GET_SD_REPORT = 0`, `mode 1, flag 0`, the same entry and the same `RESULT ok`.
   5. If `flag` is -102 (refused) or -6 (FS not up yet), auto mode did not run. Record the value. It answers the open permission questions in "The SD loader as built".
   6. Then, only with his OK again, remove the flag with `mloadsd.dol --rmflag`.
7. **No card** (an attended step: pull the card, boot HBC from another source, or use a console without one). Run with `--expect=none`. Expect `error -2 (no card, or no FAT volume on it)`, 0 listed, `elapsed_ms` of about 60, and `RESULT ok none started`.
8. **No list.** Remove `mload.txt`. Expect `error -3` and `RESULT ok` with `--expect=none`.
9. **Bad module.** Run both tests with `--expect=none`. Each must pass, and the cIOS must stay up (the check app answers, and HBC returns).
   - Change one byte of `mloadtest` on the card but keep the list's CRC. The entry result is `-15 (crc32 does not match)`.
   - Truncate the file to 100 bytes (and drop the CRC from the list). The entry result is `-13 (not a module ELF, or truncated)`.

   Leaving only the CRC out of a good module is not an error. The module starts.
10. Restore the card, the flag (absent, unless Monty wants it), and the slot as Monty wants it. Save `sd:/mloadsd.txt` from each run as the record. Add the `elapsed_ms` numbers to `docs/bench.md`.
