# The debug build (`+dbg`)

A `+dbg` build is a d2x build for finding out what IOS was doing. It has these parts:

- Counters for each module.
- One trace ring for all modules.
- The previous run's "last words".
- An ARM-side watchdog. It resets the console when the PowerPC stops checking in.
- Faults you can inject, to test the recovery paths on a real Wii.

None of it is in a release build. The modules of a build without `-DD2X_DEBUG` are byte-identical to a build without this code. We compared them hash for hash with `tools/build.sh` and `SOURCE_DATE_EPOCH` pinned.

```sh
D2X_VARIANT=dbg EXTRA_CFLAGS="-DD2X_DEBUG" tools/build.sh
make -C tests/wii/d2xdiag
python tests/wii/d2xdiag.py -- --ios=250 --scenario=usb-csw-stall,sd-low
```

`+dbg` goes after the release number in the version string (`-1-0+dbg`, and `-1-0-rc1+dbg` after an `-rc1`). The 11.1.0 release ships one as `d2x-v11.1.0+dbg.zip`. Install it only to a spare slot. Never use slot 249 of a console someone plays on. A debug build also carries the DIP trace (`DIP_DEBUG_TRACE`, [source/dip-plugin/trace.h](../source/dip-plugin/trace.h)).

## The debug area

[source/cios-lib/d2xdbg.h](../source/cios-lib/d2xdbg.h) defines it. PowerPC programs include that file as well.

- **Where it is.** 16 KB at physical `0x137A9000` in MEM2. It sits in the gap between the end of the EHCI module's RAM (`0x137A9000`) and the FAT module's code (`0x137B5000`). No d2x module uses the gap, and USBS ends lower still. IOS's page table does not map it, because MEM2 is mapped only as far as the modules reach. So MLOAD maps its 4 pages when it starts.
- **Who writes it.** MLOAD, and only MLOAD. Each module runs as its own IOS process and cannot write there. A module sends an event through MLOAD's SWI (`svc 0xcc`, commands 64 to 67). The SWI handler does the write with every permission. It runs with IRQs off, so each event is atomic. It flushes the header and the new record at once, so a hang on the very next instruction still leaves them in memory. (Until the fix in `swi_asm.s`, an `svc 0xcc` made while the caller's N flag was set lost its command number. A stray conditional instruction at the head of the vector caused this. An event sent right after a negative comparison vanished. See REVIEW.md.)
- **Who reads it.** The PowerPC reads it directly. MLOAD turns MEM2 protection off, so `0xD37A9000` (uncached) shows the area live, even while IOS is stuck. `/dev/d2xdbg` also copies it out.

| Offset | What |
|---|---|
| `0x000` | Header: magic `D2XD`, layout 1, size, IOS starts, build identity (version string and commit), build flags, SD high-speed state, records written |
| `0x040` | Watchdog: timeout, the last check-in seen and when, when it fired, its thread's checks and priority, and (`0x058`) when its reset did not take |
| `0x060` | `wd_kick`: the PowerPC adds one to check in. It is alone in its 32-byte cache line. The ARM only reads that line, so an ARM write-back never undoes a check-in |
| `0x080` | 8 fault slots |
| `0x100` | Counters for each module (EHCI 1, USBS 2, SD 3, FAT 4, DIP 5, MLOAD 6): requests, errors, retries, resets, timeouts, faults fired, the longest request (length in ticks, command, argument) and the open request |
| `0x1000` | Trace ring: 256 records of 16 bytes: Hollywood ticks (about 1898 per ms), `module << 24 \| event << 16 \| x`, `a`, `b` |
| `0x2000` | Last words: the first half as the previous IOS run left it |

**Last words.** When the debug MLOAD starts and finds a valid area, it copies the area to `0x2000` before it starts afresh. A request still open there (`cur_start` set) shows where IOS stopped. This happens after every IOS reload, and after a reset if MEM2 kept its contents. HBC's kept log at `0x91800100` survived resets on the bench Wii, so MEM2 does keep them. Whether this address survives the IOSes that run in between is checked on the Wii. A power-off clears it: after you hold the power button there are no last words (devwii, 2026-11-05). Any later load of a d2x debug IOS replaces the last words, so read them first.

### Events

| Event | Module | Meaning |
|---|---|---|
| `B` / `E` | all | A request starts (`x` command, `a` sector or offset, `b` length) and ends (`a` result, a negative result counts an error). DIP: a DI command. FAT: an IPC message (`x` = IPC command << 8 \| ioctl). |
| `R` `Z` `T` `X` | all | Retry, reset (`x` `b` Bulk-Only reset, `p` port reset and remount), timeout, error |
| `u` | EHCI | A Bulk-Only step, the letters of the EHCI event log (`x` = letter << 8 \| endpoint) |
| `H` | SD | High-speed state (`a`: bit 0 on, bit 1 fell back) |
| `D d O o m g r I i` | DIP | The DIP trace (`m` = its `R`, `g` = its `Z`) |
| `S` `A` `W` `N` `G` `F` | MLOAD | Area started, watchdog armed, watchdog fired, its reset did not take, hang requested, fault fired |

## `/dev/d2xdbg`

`IOS_Ioctl` on the device, words in and out:

| Ioctl | In | Does |
|---|---|---|
| `0x00` INFO | | out: physical address, size, layout, magic |
| `0x01` READ | offset | copies `outlen` bytes of the area |
| `0x02` CLEAR | | counters, trace and faults back to zero |
| `0x10` WD_ARM | ms (0 = off, at most 600000) | arms the watchdog |
| `0x11` WD_KICK | | checks in (or write `wd_kick` in memory) |
| `0x20` FAULT | slot, `module << 8 \| point`, count, skip, action | sets a fault (point 0 frees the slot) |
| `0x30` HANG | mode: 1 block, 2 spin, 3 spin at the top priority | hangs MLOAD's main thread. It never returns, so send it asynchronously |

## The watchdog

An MLOAD thread wakes every 100 ms on an IOS timer. Its priority is `0x7F` when IOS allows it. Otherwise it uses MLOAD's own priority, `0x79` on base 56 (`wd_prio` says which). When the watchdog is armed and `wd_kick` has not changed for the timeout, the thread does these steps:

1. It writes a `W` record.
2. It writes Priiloader's magic word `Abra` (`0x41627261`) to physical `0x017FEFF0`, so Priiloader autoboots whatever its boot state says.
3. It calls `__Dbg_UsbOff()`. This bus resets every EHCI port that has a device and leaves the port disabled, so no transaction goes to the drive across the reset. It does not free a stuck drive for the next boot (REVIEW.md, the 2026-11-08 update).
4. It clears `HW_RESETS` bit 0, a system reset that needs nothing from IOS.
5. If the console still runs 250 ms later, it puts `HW_RESETS` and the magic word back, writes an `N` record and `wd_noreset`, turns itself off and returns. IOS goes on, so the PowerPC can show what happened. (Before 4481038 the thread spun there for good with interrupts off. That stops every IOS thread and the RESET button.)

The watchdog is off after every IOS load and after the reset, and only a test app arms it. So it cannot loop, and the magic word is never left behind without a reset. It cannot help when the hang stops every thread at or above its priority, or turns interrupts off. Nothing in IOS runs then. On a console with BootMii as boot2, the reset may stop at BootMii's menu. See REVIEW.md for what the bench showed.

## Fault injection

A fault is a slot. A slot holds a module and a point, a count, a number of passes to let through first (`skip`), and an action. The module asks at each point (SWI 65, from `Dbg_Point()` in cios-lib). Only a fault that fires gets a trace record (`F`).

| Point | Modules | Where |
|---|---|---|
| `k` | EHCI, USBS | the CBW transfer |
| `d` | EHCI, USBS | each data-phase transfer |
| `c` | EHCI, USBS | the CSW transfer |
| `q` | SD, FAT | each SD transfer attempt, each FAT IPC message |
| `i` | DIP | each DI command the plugin handles |

| Action | Effect |
|---|---|
| 1 ERROR | EHCI: `-ENODEV` (the device gone: port reset, remount). USBS: -1. SD: the attempt fails. FAT: `FS_EFATAL`. DIP: `DIP_EIO`, Nintendo's DI module not called |
| 2 STALL | USB: a STALL (EHCI a short transfer, USBS -7004) |
| 3 LOSE, 4 TIMEOUT | USB: `USBSTORAGE_ETIMEDOUT` |
| 5 DELAY | sleeps `arg` ms, then goes on (any point) |
| 6 BLOCK, 7 SPIN | the module's thread stops or spins for good (any point): a controlled IOS hang |
| 8 SDLOW | SD: falls back from high speed, as a failed transfer would |
| 9 BIG | USBS: the whole data phase in one transfer when the buffer is direct, past IOS58's 16 KB limit: the real `/dev/usb/ven` hang |

The host tests (`tests/host/dbg`, `ums/test_ums_dbg`, and the USBS, SD and FAT `_dbg` tests) run each module's hooks against the real debug-area code, built for the PC.

## d2xdiag

[tests/wii/d2xdiag](../tests/wii/d2xdiag/main.c) and its runner [tests/wii/d2xdiag.py](../tests/wii/d2xdiag.py) do the following:

- Reload to the cIOS and print its identity.
- Print the last words and this run's area.
- Arm the watchdog with `--wd=S`, and check in as they work.
- Send every workload call asynchronously, with a 15 s limit. A call that does not come back is the result. d2xdiag shows the debug area as it stands, read from MEM2 without asking IOS. Then it stops checking in and shows what the watchdog does.
- Run scenarios (`--scenario=a,b,...`). Each scenario sets a fault, does a short read-only workload, and checks that the fault fired and the module recovered:
  - `usb-csw-stall`, `usb-csw-lost`, `usb-data-stall`, `usb-cmd-timeout`, `usb-delay`
  - `sd-error`, `sd-low`, `sd-delay`
  - `di-error`

The hang scenarios are:

- `hang-block`, `hang-spin` and `hang-top`: MLOAD's main thread.
- `usb-spin`: the USB module's thread.
- `usbs-big`: base 58, the real 32 KB hang.

Each hang scenario does these steps:

1. Arm the watchdog (default 20 s).
2. Save `sd:/d2xdiag-pre.txt`.
3. Start the hang.
4. Stop checking in, and show the area live on the TV until the reset.

The runner refuses them without `--attended`. After the reset, it waits for HBC and runs d2xdiag again. The scenario passes when the last words show the watchdog fired.
