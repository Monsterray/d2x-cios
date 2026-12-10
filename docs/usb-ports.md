# USB ports: how d2x picks a drive, and the plan for both ports

Status: implemented, host-tested, and run on one Wii (lrwii, base 57 build in a spare slot, 2026-12-09; the release build only, not +dbg). With a drive in each rear socket: SET_PORT(1) returns 0 and reaches the top drive at high speed (64-sector read 1.85 ms, 18.97 MiB/s at 2048 sectors; base 58 gave 13.8); the bottom drive reads as before (18.08 vs 18.07 MiB/s); write-back changed nothing; alternating ports 0 and 1 read the right drive each time (wrong=0). Not yet run: the default-port-1 path (top drive only), a device that is not storage in the top socket, the +dbg build. Sections 1 to 5 are the investigation and design, as written before the code. Section 7 says what exists and where it differs from the design. Section 8 is the client API for loader authors. Section 9 has the limits. Sections 6 and 10 have the Wii test. Paths are relative to the repository root.

## 1. How each driver picks a port today

### EHCI module (bases 56, 57, 38 and the rarely used ones)

- The module has no port selection. A loader can send the "set port" ioctl (`('U'<<24)|('M'<<16)|('S'<<8)) + 0x83`). It gets `IPC_EINVAL` from `__EHCI_Ioctlv()` (`source/ehci-module/loop.c:274`, the UMS cases are at `loop.c:147-228`).
- EHCI root port 0 is the only port ever used for storage. `__USBStorage_Init()` (`source/ehci-module/tinyehci/usbstorage.c:1505-1570`) loops over `ehci->num_port`. But it calls `ehci_reset_port(0)` (`:1525`), reads `port_status[0]` (`:1545`) and returns at the first port that has no device (`:1541-1565`). It never reaches a device on any other port.
- The recovery code uses port 0 as well: `ehci_reset_port2(0)`, `ehci_reset_port(0)`, `ehci_port_power_cycle(0)` (`usbstorage.c:1677`, `:1684`), `ums_portsc()` (`:1716-1718`) and the dead-state write (`:1740`).
- Port ownership. `EHCI_Init()` (`source/ehci-module/tinyehci.c`) sets `num_port = 4` and calls `ehci_release_ports()`. That function hands EHCI ports 1 and 2 to the OHCI companion controllers, whatever is plugged in. It also hands over any port with nothing or a USB 1.1 device on it (`tinyehci/ehci.c:969-982`, condition `i==1 || i==2 || !(PORT_CONNECT&status) || PORT_USB11(status)`). At the first open of `/dev/usb2` (`loop.c:426-432`), `ehci_discover()` (`ehci.c:953-965`) enumerates every port that EHCI still owns. So this tree keeps ports 0 and 3.
- All storage state is one global set: `__usbfd`, `__lun`, `__mounted`, `__vid`, `__pid`, `ums_init_done`, `first_access` (`usbstorage.c:224-234`), `unplug_device` (`ehci.c:165`) and the dead-state counters (`usbstorage.c:1712-1714`). The module handles one drive at a time.
- `ums_mode = fd` (`loop.c:159`) remembers the fd that sent UMS_INIT. The sector ioctls do not check which fd sent them (`loop.c:180-202`). So every client of `/dev/usb2` (loader, FAT module, DIP plugin) shares the one drive.

### USBS module (base 58, `source/usb-module`)

- The module has no port concept. IOS58's own USB stack lists devices. `usbstorage_IsInserted()` (`usbglue.c:55-183`) asks `USB_GetDeviceList()` for mass-storage devices (at most `DEVLIST_MAXSIZE` 8, `usbglue.c:13`). It mounts the first one that works and then remembers it by VID/PID (`:84-102`). A drive in either physical port works, as long as it is the only drive. With two drives, the first in IOS's list wins. Two identical drives (same VID/PID) cannot be told apart.
- `usb_device_entry` carries only `device_id`, `vid`, `pid` and `token` (`usb2.h:152-157`). IOS58 gives no port number through this interface.
- Unknown ioctls return `IPC_EINVAL` (`usb-module/main.c:31`, `default: break`), so the port ioctl fails here too. Loaders ignore that result.
- The module has one handle (`__usbfd`, `__lun`, `__vid`, `__pid`, `__mounted`, `usbglue.c:20-28`).

### What loaders send

USB Loader GX (`source/usbloader/usbstorage2.c` in its repository, the same on every branch we have):

- It defines `USB_IOCTL_SET_PORT = UMS_BASE+0x83` (`:56`). It sends the ioctl with one `u32` input (`:148`), before `USB_IOCTL_UMS_INIT` (`:99-102`) and before each capacity, read and write call (`:164`, `:197`, `:314`).
- The loader handles the settings value "both ports" (`Settings.USBPort == 2`) itself. It switches the port back and forth on one fd. The loader's own comment: "Port = 2 is handle in the loader, no need to handle it in cIOS" (`:135`).
- The GX code assumes that the cIOS keeps **one mounted drive per port** and swaps on `SET_PORT`. It calls `UMS_INIT` once per port and later only swaps.
- `GameBooter::ShutDownDevices()` sends the game's port again before the game starts (`GameBooter.cpp:257-269`).
- GX opens `/dev/usb2`, then `/dev/usb123`, then `/dev/usb/ehc` (`usbstorage2.c:71-73`, `:94-96`).
- WiiFlow and CFG use the same ioctl numbers (from their sources as of the d2x v9 era, not checked again here).
- DI device numbers sent to the DIP plugin: 1 = USB, 2 = SD (`dip-plugin/frag.c:30-31`, `dip-plugin/plugin.c:536-608`). Nothing in them names a port.

## 2. How the FAT module and the NAND emulation reach the drive

```
loader ----------------------------------------------> /dev/usb2 (EHCI or USBS module)
FAT module  (own thread, device "fat") --- cios-lib/usbstorage.c ---> /dev/usb2
DIP plugin  (in Nintendo's DI module)  --- cios-lib/usbstorage.c ---> /dev/usb2   (fraglist games)
                                       --- dip-plugin/wbfs.c ------> /dev/usb2   (WBFS games, devFs[0])
ffs-plugin  (in Nintendo's FS module)  --- IPC to "fat" -----------> FAT module
```

- `cios-lib/usbstorage.c` is a client library. Each module that needs it links it in. It opens `"/dev/usb2"` (`:44`, `:185`) and keeps one static fd and sector size (`:47-50`). It sends `UMS_INIT`, `GET_CAPACITY`, `READ_SECTORS` and `WRITE_SECTORS` (`:190`, `:158`, `:91-94`). It splits requests at 64 sectors (`:41`). It never sends a port.
- The FAT module has two FatFs volumes: 0 = SD, 1 = USB (`fat-module/fat_wrapper.c:43`, `diskio.c:18-19`). `IOCTL_FAT_MOUNT_USB` (0xF2, `fat-module/main.c:98`, `:376`) calls `FAT_Mount(1, partition)`, which calls `usbstorage_Init()` (`fat_wrapper.c:127-165`).
- The ffs-plugin (NAND emulation) reaches the drive only through the FAT module. `FAT_Init()` opens `"fat"` and sends `IOCTL_FAT_SETNANDPATH` (`ffs-plugin/fat.c:98-124`, `ffs-plugin/plugin.c:184-187`).
- After a fake IOS reload, the DIP plugin mounts again what the loader had set up. `DI_InitEmulation()` reads the saved config and mounts USB or SD (`dip-plugin/plugin.c:221-237`): `device = (mode & ISFS_MODE_SDHC) ? 0 : 1` (`:227`). The modes are NAND 0, SDHC 1, USB 2 (`cios-lib/isfs.h:39-42`). The saved config has no port field.
- Consequence: today every path (loader, FAT, DIP) ends at "the one drive of /dev/usb2". Suppose the loader chose a port through the global state of `SET_PORT`. That port would also move the FAT module's and the DIP plugin's reads. That is the hazard of a global "current port".

## 3. Why d2x-alt lost NAND-emulation compatibility

What the repository shows. The history is in `upstream/d2x-alt`. It is d2x v9 (r49) plus the vWii bases, 2012-12-20/22 (`data/Changelog.txt` "d2x v9", "d2x-alt v10").

- v9's EHCI module was a new one. Its changelog lists these changes:
  - "EHCI ioctl command to specify the current usb port".
  - "plug&play" through an interrupt callback.
  - Reads and writes of up to 64 KB.
  - A watchdog timeout ioctl.
  - Thread priority 0x48 to 0x78.

  The code:
  - `SET_PORT` at `loop.c:225` of commit `450702a`.
  - A global `current_port` (`tinyehci/ehci.c:525`).
  - Per-port arrays `ums_init_done[2]`, `__usbfd[2]`, `__lun[2]`, `__mounted[2]`, `unplug_device[2]` (`usbstorage.c:95-104`).
  - `config.useUsbPort1` and `ehci_acquire_port()` (`ehci.c:1013`).
  - It released all four ports at start and took port 0 or 1 back on demand, with `num_port = 2`.
- v9 also removed the SDHC and FAT modules "to prevent random freezing with the new EHCI module". FatFs moved into the ffs plugin. The SDI and EHCI/USBS modules got a second device name without the leading slash (`dev/sdio`, `dev/usb2`). The changelog says this is "required by nand emulation to prevent deadlock since we have to open the sd card from inside the fs-plugin". NAND emulation ran FatFs on Nintendo's FS thread and called the USB module from there.
- d2x v10 (the base of this fork) "reverted to r43, i.e. last v8 revision". It ported back the v9 fixes for descriptors and ReadCapacity (commit `4dae153`). That brought back the separate FAT and SDHC modules and the one-port EHCI module. The Changelog gives no reason beyond "reverted". The repository has no bug list for v9.
- Reading of the evidence (an inference, not a stated cause): v9 mixed two designs.
  - (a) The port was one global value. Any client that switched ports (a loader, while the FAT or DIP code read in the background) moved everyone's reads.
  - (b) v9 merged the storage and FAT stack into the FS thread to avoid deadlocks. That is where the NAND-emulation compatibility problems (error 002, save creation, shutdown) would show.
  - Our plan keeps the v8/v10 process layout (separate FAT module). It avoids (a) with per-fd ports.

## 4. IOS and hardware limits

| Limit | Value | Source |
| --- | --- | --- |
| IOS58 `/dev/usb/ven`: bytes per bulk transfer | 16 KB. A 32 KB transfer never returned and needed a power cycle (2026-11-05) | `docs/usb-storage.md`, "USBS transfer sizes" |
| Cost of one `/dev/usb/ven` transfer | about 1 ms, whatever the size | same |
| EHCI one transfer | below 64 KB (u16 length). The module uses 32 KB commands | `docs/usb-storage.md`, "The layers" |
| Hollywood EHCI port power | no switching (HCSPARAMS 0x2204, PPC 0), so no power cycle of a drive | REVIEW.md, 2026-11-08 update |
| A drive left mid-transfer by a console reset | stays stuck. Only unplugging frees IOS | same |
| EHCI module code | 0x5000 region, 17864 bytes used, 2616 free (release), 1448 free `+dbg` | `docs/module-size.md` |
| EHCI module RAM | 0x24000 region. Module heap 16 KB (`heapspace[0x1000]` u32, `ehci-module/main.c`) | `link.ld`, `main.c` |
| USBS module code | 0x3000 region, 740 bytes free (release), 356 free `+dbg` | `docs/module-size.md` |
| USBS module heap | 32 KB (`heapspace[0x2000]` u32, `usb-module/main.c`), of which 16 KB is the bounce buffer | `docs/usb-storage.md`, `usb-module/main.c` |
| FAT module code | 20480 bytes region, 2448 free | `docs/module-size.md` |
| Which EHCI root ports are the two external sockets | **Measured: root port 0 is the bottom rear socket, root port 1 the top one.** Root port 2 is the internal Bluetooth module (full speed, OHCI1), root port 3 is unused. d2x v9 and Hermes used 0 and 1 too. | wii-bench facts `storage-usb.hollywood.rear-ports-ehci`, `storage-usb.bench.port-map` (register reads on two Wiis, 2026-12-08) |
| USBS: which physical port a device is on | IOS58 does not say. It gives only `device_id`, VID/PID | `usb2.h:152` |

Memory cost of a second drive (the figures below are the estimates made before the build, and section 7.2 has the real sizes):

- EHCI: one `usbstorage_handle` is about 170 bytes (two 16-entry u32 arrays plus fields, `tinyehci/usbstorage.h`). With the scalar state above, that is about 200 bytes of RAM per port, and one more CBW/CSW buffer from the 16 KB heap. The estimate for the code cost was 300-500 bytes against 2616 free.
- USBS: a second handle is small. Do not allocate a second 16 KB bounce buffer. One shared buffer keeps the 32 KB heap as it is, because the module is single-threaded. The code is the constraint: 740 bytes free in release, 356 in `+dbg`.

## 5. Design: the smallest change

Rules: the default stays as today. A loader that never sends the port ioctl keeps port 0 (EHCI) or "the first mountable drive" (USBS). No new behaviour at boot.

### 5.1 EHCI module

1. **Port per fd, not global.** `/dev/usb2` keeps a small table `fd -> port` (default 0). 8 entries is enough: loader, FAT module, DIP plugin, test tools. `USB_IOCTL_UMS_SET_PORT` (0x83, one `u32` in, 0 or 1, else -1) sets the port of the calling fd. `IOS_CLOSE` clears the entry. Every UMS and WBFS ioctl looks up the port of its fd and selects that drive. Result: the loader's fd can use port 1 while the FAT module's fd uses port 0 (or the reverse). They do not interfere. The v9 global `current_port` could not do this.
2. **One drive context per logical port (two).** Bundle the per-drive state of section 1 into a `struct ums_ctx` and switch by copying. `ums_select(port)` saves the live set into `ctx[cur]` and loads `ctx[port]`. The module loop is single-threaded, so this needs no locks. It keeps the 1900-line `usbstorage.c` almost untouched (no `[port]` on every access). It costs about 200 bytes of RAM and a `memcpy`-sized function.
3. **Port number in the hardware calls.** Replace the hard-coded `0` in `ehci_reset_port(0)`, `ehci_reset_port2(0)`, `ehci_port_power_cycle(0)`, `ums_portsc()` and the dead-state write with the current context's EHCI port. `__USBStorage_Init()` initialises the selected port only.
4. **Take port 1 on demand.** `ehci_release_ports()` keeps releasing port 1 at boot (no change for anyone). When `UMS_INIT` first selects port 1, take the port back from OHCI with the v9 sequence (`ehci_acquire_port()`, `450702a:source/ehci-module/tinyehci/ehci.c:1013`): flip PORT_OWNER, disable, flip back, enable. Then reset and enumerate it. A full-speed device goes back to OHCI by itself, as before. Put the new function in a new header (`ehci.c` is not valid UTF-8, so the Edit tool cannot edit it).
5. **Port map.** `logical port 0 -> EHCI port 0`, `logical port 1 -> EHCI port 1` (v9's mapping), in one table. If the Wii test shows that the second socket is EHCI port 3, one line changes.
6. **Both drives at once.** Feasible: two contexts, two enumerated devices (`dev->id = port+1` already gives distinct USB addresses), one controller. Each request runs to completion on one drive. The 10-second keepalive (`__EHCI_Watchdog`, `loop.c:313-345`) must read a sector from each mounted drive. It skips dead or unplugged drives (`USBStorage_Keepalive_Ready()`), so a head-parking disk on port 1 stays awake as well.
7. **Failure isolation.** A drive that is unplugged, stuck or dead on one port sets only its own context's `unplug_device` and dead state. The unlimited wait for a replug (rule 1 in `docs/usb-storage.md`) is the existing hazard. It holds the module's single thread, so a request to a gone drive on port 1 would also stall port 0. Keep the existing rule for port 0 (no change in behaviour). Give the second port a bounded wait (fail at the request deadline), or say so as a known limit. Decision for the maintainer.

### 5.2 USBS module

1. `SET_PORT` is accepted (per fd, same table idea). It means "the Nth mass-storage device in IOS's list that mounts" (N = 0 or 1), because IOS58 gives no physical port. With one drive plugged in, port 0 is that drive and port 1 is "no device". Nothing changes for anyone who never asks.
2. Two handles (`__usbfd[2]`, `__lun[2]`, device ids, `__mounted[2]`) with one shared bounce buffer. Mount by `device_id`, not by VID/PID, so two identical drives can be told apart.
3. Open question that only a Wii can answer: whether IOS58's list order is stable and follows the physical port. The test steps below record it.
4. Cost: code is the problem (740 bytes free). Build it and look at the numbers before going on.

### 5.3 FAT module, NAND emulation, DIP (clients)

- `cios-lib/usbstorage.c` gets `usbstorage_SetPort(u32 port)` (default 0, applied before `UMS_INIT`). A client that never got a port is byte-for-byte as before.
- `IOCTL_FAT_MOUNT_USB` accepts an optional second input vector, the port (`inlen > 1`). A missing vector means 0. `FAT_Mount()` shuts the USB client down and opens it again when the port changes. The FAT module needs only one USB volume: it serves the NAND-emulation drive. The loader's own game drive is the loader's own fd. So NAND emulation on port 1 with games on port 0 (or the reverse, or both on port 1) works without a third FatFs volume.
- DIP: a new DI device number 3 = "USB, port 1" for `WBFS_OPEN` and `SET_FRAGLIST` (`dip-plugin/plugin.c:536-608`, `frag.c:30-31`, `wbfs.c:32`). Old loaders send 1 or 2 and see no change.
- Emulation across the fake IOS reload: the saved `ffsConfigState` needs the port too (`dip-plugin/plugin.c:221-237`, `:638-661`). A new field in a saved structure risks old config files. Use a spare bit of `mode` instead (a new bit above `ISFS_MODE_USB`, `cios-lib/isfs.h:39-42`), so the struct keeps its size.
- Loaders must send the port to the FAT module and use device 3. The cIOS side can be built and tested without them (the host tests and `umsbench`).

## 6. Open items and the Wii test (nothing run yet)

Steps 2 and 3 settle the open items. `umsbench --port=N` and `--alternate` exist now (section 7.1).

Open:

- Which EHCI root ports the two sockets are (0 and 1, or 0 and 3). One line of the port map changes when it is known.
- Whether USBS list order follows the physical port.
- Whether taking EHCI port 1 back from OHCI at run time works on Hollywood (v9 did it, this tree never has).
- Code size of the USBS change. Section 7.2 has the built size.

Wii test (attended, with Monty at the Wii, never unattended: a USB hang inside IOS needs a power cycle). Use `devwii` or `lrwii`, never `prod`, never lrwii slot 249. Installing a cIOS writes NAND, so get Monty's OK for the slot and base first (`tests/wii/install_cios.py`, CONTRIBUTING.md "What needs a real Wii"). Use two **scratch** drives whose data nobody needs. Never use the SanDisk "USB 3.2Gen1" (60088319 sectors), which lands stale data on writes.

1. Read only first. In a spare slot (EHCI base 56 or 57, and base 58 for USBS), run `make -C tests/wii/umsbench`. Then run as a queue job `python tests/wii/umsbench.py -- --ios=N` with drive A in the lower socket only. Then put drive A in the upper socket only. Today's cIOS (without the new code) shows which sockets work at all. Record which one answers.
2. With the new build, run `umsbench --ios=N --port=P` (it sends `SET_PORT` before `UMS_INIT`). Put drive A in socket X and nothing in the other. Try P=0 and P=1 and record which socket is which port. This settles the port map and the USBS ordering question.
3. Plug in both drives. Run a read test on each port (`--port=0`, `--port=1`). Then send alternating requests on one fd (`--alternate`). It prints an `ALTERNATE ... wrong=N same_drive=M` line, and both must be 0. The capacity and the first sector of each drive must stay distinct (compare a volume label or a pattern written beforehand).
4. Run two clients at once (two umsbench fds, or umsbench plus a loader), one on each port.
5. Write test on the two scratch drives only, `--pattern=N`, one port at a time, then both.
6. Unplug the drive in one socket while the other drive is being read. Expected: the unplugged port's requests wait or fail by the rule chosen in 5.1(7). The other port keeps working. A replug recovers. Have Monty's hand on the plug and the power button.
7. Last, with a loader: NAND emulation on one port and a game on the other. This needs the loader changes of 5.3.
8. Check the second socket after a failed or finished mount (section 9.1). Put a LAN adapter in it, send `UMS_INIT` on port 1 (it fails), then check that the adapter works for IOS. Do the same with a keyboard in the empty socket after a `UMS_INIT` that found nothing. Read only, no drive needed.

Run the host tests first: `tools/build.sh test`, then `EXTRA_CFLAGS=-Werror tools/build.sh`.

## 7. What exists

The design commit is `debcb99`. The review fixes are in commits `2575b59` and `4d5af85` (host-tested, none run on a Wii).

### 7.1 Where it is

- **EHCI module (`source/ehci-module`): two drives, one controller.**
  - `tinyehci/usbstorage.c` keeps the live drive state and parks the other in `ums_park[]`. `USBStorage_Select(port)` swaps them (the module loop is single-threaded).
  - `ums_root_port[UMS_PORTS] = { 0, 1 }` (`usbstorage.c` ~:249) maps the logical port to the EHCI root port. Root port 1 is the top rear socket (measured, section 4).
  - The USB address of a drive is `cnt = port + 2`. This replaces section 5.1 point 6, which said `dev->id = port + 1`.
  - Port 1 comes back from OHCI at the first `UMS_INIT` on it, and goes back when no drive is mounted on it (section 7.3). Port 1 looks at the port's connect bit, and resets and enumerates in the one call. So a drive plugged in after boot mounts with one `UMS_INIT` (a host test found that). Port 0 is unchanged and still needs a second `UMS_INIT` after a late plug.
  - The wait for a replug on port 1 is bounded: `UMS_GONE_MS` = 3000 ms (`usbstorage.c` ~:258), then the request fails. So a gone drive on port 1 cannot hold the module's single thread. Port 0 keeps the old unlimited wait.
  - The 10-second keepalive loop in `loop.c` covers both ports.
- **fd table (`fdport.h`, shared by the EHCI and USBS modules).**
  - It has 12 slots for the fds that are on port 1 or sent `UMS_INIT`. An fd on port 0 that never sent it needs no slot. It also has 4 reserve slots for the marks of refused fds (section 7.3).
  - A new fd is on port 0. `SET_PORT` = `UMS_BASE+0x83`, one `u32` input. The value is 0 or 1, else -1 (and the fd is cut off, section 7.3).
  - Every UMS and WBFS request selects its fd's port first (`loop.c`). `IOS_CLOSE`, and a new open of the device, clear the entry.
- **USBS module (`source/usb-module`).**
  - IOS58 gives no port number, so port 0 is the first mass-storage drive that mounts and port 1 is the second. The module matches drives by `device_id` plus VID and PID, so two drives of one model are two drives.
  - It scans port 1 only after a client sent `SET_PORT 1`. A client that never does behaves as before. Both handles use one shared 16 KB bounce buffer.
  - The `+dbg` build has **one port**. `USBS_PORTS` is 1 there (`module.h`). `SET_PORT` is not handled and returns -101. Loaders ignore that, but `usbstorage_SetPort(1)` and DI device 3 see an error.
  - **Known gap:** the `+dbg` build does not have the fd table of section 7.3. It has 36 bytes free and the table costs about 150. A client that asks for port 1 gets -101 and stays on the one drive. With two drives plugged in, it reads and writes the first one. Use the release USBS (or the EHCI module) for two ports.
- **cios-lib (`cios-lib/usbstorage.c`).** `usbstorage_SetPort(u32 port)`. Port 0 sends nothing, so a client that never calls it is as before. Otherwise the client sends `SET_PORT` before `UMS_INIT` and again after each reopen. A change of port closes an open client, so the next `usbstorage_Init()` opens it again with the new port.
- **FAT module (`fat-module/main.c` only, not `fat_wrapper.c`, which another branch rewrites for FatFs R0.16).**
  - `IOCTL_FAT_MOUNT_USB` (0xF2) takes an optional second input vector, a `u32` port (0 or 1, anything else returns `IPC_EINVAL`). No vector means port 0.
  - A port other than the open client's unmounts volume 1, closes the client and mounts again.
  - Host test `ioctlv_mount_usb_port` in `tests/host/fat/test_fat.c`. The length check uses `sizeof(u32)`, because `s32` is 8 bytes on the host.
- **DIP plugin (`dip-plugin/wbfs.c`, `frag.c`, `plugin.c`).**
  - **DI device 3 = "USB, port 1"** for `IOCTL_DI_WBFS_SET` and `IOCTL_DI_FRAG_SET`. It works like device 1, but first sends `SET_PORT 1` on the DIP's own fd (WBFS) or client (fraglist).
  - The DIP config saves the device number across the fake IOS reload as before, so the reload opens port 1 again.
  - The loader must already have started that port (`UMS_INIT` after `SET_PORT 1` on its own fd). The DIP sends no `UMS_INIT` for WBFS, and device 1 does not either.
- **NAND emulation port: `ISFS_MODE_PORT1` = 0x200** (`cios-lib/isfs.h`). Set it in the `mode` of `ISFS_SetMode` together with `ISFS_MODE_USB`.
  - The FFS plugin keeps `mode` as given. After a fake reload, `DI_InitEmulation()` mounts the FAT module's USB volume on port 1 when the bit is set (`dip-plugin/fat.c` sends the port vector). No struct field was added.
  - A loader's own first mount goes straight to the FAT module (0xF2 with the port vector).
- **umsbench.** `--port=N` sends `SET_PORT N` before `UMS_INIT` (it always sent 0 before). `--alternate` starts the other port on the same fd. It then switches ten times and checks the capacity and one sector of each port (an `ALTERNATE` line).

### 7.2 Sizes

Bytes used in the module's `exe` region, with the free bytes in brackets. The first two-port build (before the review fixes of section 7.3) is in the last column. FFSP, ES and MLOAD are not changed (MLOAD 5456 release, 8164 `+dbg`, FFSP 6700, ES 2872).

| Module | Before (`docs/module-size.md`, release) | Release | `+dbg` | First two-port build (release / `+dbg`) |
| --- | --- | --- | --- | --- |
| EHCI | 17864 (2616) | 19120 (1360) | 20424 (56) | 18840 (1640) / 20152 (328) |
| USBS | 11548 (740) | 12108 (180) | 12252 (36) | 11952 (336) |
| FAT | 18032 (2448) | 18232 (2248) | 18864 (1616) | |
| DIPP | 6448 (1744) | 6716 (1476) | 7760 (432) | |

The review fixes cost 280 bytes (release) and 272 bytes (`+dbg`) in EHCI. They cost 156 bytes in the USBS release build and nothing in USBS `+dbg`.

### 7.3 After the review

An Opus review found four defects. Commits `2575b59` and `4d5af85` fix them. Section 9.1 documents the open points.

- **The second socket goes back to OHCI.**
  - `ehci_release_port()` (`tinyehci/ehci_acquire.h`) writes `PORT_OWNER`, as `ehci_release_ports()` does at boot, and forgets the enumerated device.
  - It runs when a `UMS_INIT` on port 1 ends without a mounted drive. Examples: an empty socket, a high-speed device that is not storage such as the official LAN adapter, or a mount that fails. It also runs in `UMS_UMOUNT` on port 1.
  - The next `UMS_INIT` on port 1 takes the port again.
  - A drive that is unplugged while mounted keeps the port, because the wait for a replug needs it. The loader's next `UMS_INIT`, or its `UMS_UMOUNT`, gives the port back.
  - Port 0 is unchanged. The failed-init path on port 1 no longer runs the port-0 style second reset (`ehci_reset_port2`).
- **A reused fd starts clean.** Each successful open of `/dev/usb2` (EHCI `loop.c`, USBS `main.c`) clears the fd's slot. An fd number reused without an `IOS_CLOSE` does not inherit port 1 or an earlier `UMS_INIT`.
- **A refused `SET_PORT` cuts the fd off.**
  - `SET_PORT` is refused when all 12 slots are taken or the port does not exist. The module then marks the fd `PORT_BAD`. Every ioctlv of that fd except `SET_PORT` returns -1. This lasts until the fd sends `SET_PORT 0` (or a `SET_PORT` that works) or closes.
  - Before, a loader that ignored the result (GX does) read and wrote port 0's drive while it meant port 1.
  - The marks use the 4 reserve slots. With all 16 slots taken, the mark has no room either. That is more fds than the module will ever have.
  - Host test: with every slot on port 1 taken, the next fd's reads fail and never reach port 0's drive.
- **The keepalive follows the open fds that sent `UMS_INIT`.** The EHCI `ums_mode` variable (the last fd that sent it) is gone. The fd table records `UMS_INIT` per fd. The 10-second keepalive, and the block on opening `/dev/usb2/VID/PID`, run while any such fd is open. When the FAT module closes its client on a change of its port, the keepalive for the loader no longer stops.

### 7.4 Tests

`tools/build.sh test`: ums 52, usbs 25 (async 6), fat 19. The EHCI tests include twelve for two ports. The USBS tests cover both ports, the default unchanged, port 1 empty then plugged, unplug one, one buffer, and a failing drive. Release and `+dbg` builds with `-Werror` are clean.

The host tests do not reach the dispatch in `loop.c` and `main.c` (the early return for a `PORT_BAD` fd, the forget at open). `tests/host/ums/ums_unit.c` repeats the routing of a read (`ums_fd_read`). The rest is checked by reading.

### 7.5 The top socket at start (Monsterray/d2x-cios#2)

Until this change, `ehci_release_ports()` handed root port 1 to OHCI at every start, so a high-speed drive in the top socket ran at USB 1.1 for IOS and the EHCI module saw it only after a `UMS_INIT` on port 1 took the port back (`ehci_acquire_port`, never run on a Wii before).

- **At start (`EHCI_Init`).**
  - `ehci_release_ports()` keeps root port 1 when the device there is not low speed. It still always releases root port 2 (Bluetooth), and any empty or low-speed port.
  - `ehci_startup_recover()` resets the kept port as it does port 0. A full-speed device does not enable, so that reset hands it to OHCI (as before for port 0).
  - `ehci_keep_storage_port(1)` (`tinyehci/ehci_enum.h`) enumerates what is left, a high-speed device, within the open's budget (`EHCI_ENUM_DISCOVER_MS`). It reads the configuration descriptor and keeps the port only for an interface of class 8 (mass storage). Anything else (a LAN adapter, a hub, a device that does not answer) goes to OHCI as before, so IOS can use it.
- **The default port.** When root port 1 kept a drive and root port 0 has nothing for EHCI, `ums_default_port` is 1. `loop.c` copies it to `fdport.h`'s `port_dflt`: an fd that never sends `SET_PORT` (the FAT module, the DIP plugin, a loader that does not know about ports) then gets the top drive. Otherwise it is 0, as before. It is decided once, at start: a drive plugged into the bottom socket later does not change it.
- `SET_PORT 0` and `1` choose the socket, whatever the default. With the default at 1, an fd on port 0 takes a slot of the fd table and an fd on port 1 does not.
- **`+dbg`** has no room for this (40 bytes free in EHCI `exe`, section 7.2 and `docs/module-size.md`). There `EHCI_Init()` releases root port 1 at start as before and the default stays 0; `SET_PORT 1` still reaches the top socket through `ehci_acquire_port`.
- Sizes (EHCI `exe`, of 20480): release 19464 (1016 free), +336 bytes over develop's 19128; `+dbg` 20440 (40 free), +8. USBS release +4 (12120). Measured from the build's program headers.
- Host tests: `boot_keeps_a_drive_in_the_second_socket`, `boot_gives_a_device_that_is_not_storage_to_ohci` (also a device that never answers: released within 6 s), `default_port_1`. The sim (`tests/host/ums/sim.c`) answers the configuration descriptor request; `sim.not_storage` makes the interface vendor class. `ehci_release_ports()` itself is in `ehci.c`, which the host tests do not build.
- `umsbench --port=none` sends no `SET_PORT`, so the fd gets the default port.

## 8. Using it: the client API

For loader authors (USB Loader GX, WiiFlow) and anyone who opens `/dev/usb2`:

- **Your own fd.** Send ioctlv `UMS_BASE+0x83` (`('U'<<24 | 'M'<<16 | 'S'<<8) + 0x83`) with one `u32` input (0 or 1) before `UMS_INIT` on that fd. Every later request on that fd uses that port's drive. Different fds can use different ports at once. USB Loader GX already sends it this way (`usbstorage2.c`), so its "port 1" setting works once the cIOS answers. Its "both ports" mode works too (it switches on one fd, and `UMS_INIT` is per port).
- **FAT module (NAND emulation, save files).** `IOCTL_FAT_MOUNT_USB` (0xF2): vector 0 = partition (`s32`), vector 1 = port (`u32`). Send one vector for port 0.
- **DIP.** `IOCTL_DI_WBFS_SET` and `IOCTL_DI_FRAG_SET`: device 1 = USB (port 0), 2 = SD, **3 = USB port 1**. Start port 1 on your own fd first.
- **NAND emulation mode.** `ISFS_SetMode(ISFS_MODE_USB | ISFS_MODE_PORT1 (0x200), path)`, so that the remount after a fake IOS reload uses port 1.
- An older cIOS answers the new calls with an error (`IPC_EINVAL`). Treat a failed `SET_PORT 1` as "no second port".
- **Check the result of `SET_PORT`.** When it returns an error, this cIOS (release builds) fails every later request of that fd. This lasts until the fd sends `SET_PORT 0` or closes. A loader that ignores the result gets errors instead of the wrong drive. The `+dbg` USBS build does not do this (section 7.1).

By design these combinations work: NAND emulation on port 1 with the game on port 0, the reverse, or both on one port. One FAT USB volume serves the emulation.

## 9. Limits and risks

- **WBFS state is one global** in each USB module. One WBFS disc is open at a time, whichever port it is on. Opening one on port 1 replaces one on port 0.
- **The UMS mode is per fd, not per port.** The keepalive runs while any open fd has sent `UMS_INIT` (section 7.3). The sector requests do not check it, as before.
- **The `main.c` dispatch is not host-tested** (EHCI `loop.c` and USBS `main.c`). The host tests drive the storage code and `fdport.h`, not the IPC loop. Reading is the only check of the `SET_PORT` case, the per-request port select, the refusal of a `PORT_BAD` fd and the forget at open.
- USBS: which drive is "port 1" follows IOS's device list and the order in which drives mount. It is not the physical socket.
- `+dbg` USBS has one port, `+dbg` EHCI two. USBS release has 180 bytes free (36 `+dbg`) and `+dbg` EHCI 56. The next change in either needs a size check.
- The fd table has 12 slots for the fds on port 1 or that sent `UMS_INIT`. The loader, the FAT module and the DIP plugin each take one when they use the drive. A 13th fd that asks for port 1 is refused (and cut off). An fd that finds no slot for its `UMS_INIT` is not counted, so the keepalive can then stop early but never run on.
- A hang inside IOS (a stuck drive, a replug during a transfer) is not recoverable without a power cycle: see section 6.

### 9.1 Release notes

For the release notes and loader authors, and the points to settle on a Wii:

- **Visible change for USB Loader GX users with an old "USBPort 1" or "both ports" setting.** Until now the cIOS answered `SET_PORT` with `IPC_EINVAL`. GX ignored it and used port 0, whatever the setting said. With this cIOS the setting takes effect: port 1 is a real second drive. Suppose the games were on the drive in the first socket and the settings still say "port 1" or "both". The user then sees the second socket's drive (or nothing, when it is empty) where the first drive used to be. Tell users to set the port again.
- **USBS (base 58) matches drives differently in release and `+dbg`.** Release tells two drives apart by IOS's device id plus VID and PID. `+dbg` has one port. It matches by VID and PID only.
- **USBS: a mass-storage device that will not mount stalls the thread.** Port 1 is enabled when a client sent `SET_PORT 1`. Then every `ISINSERTED` opens the unmounted mass-storage devices again, to see whether they mount now. A card reader with no card, or any device that fails to mount, costs that attempt each time. It holds the module's single thread while it runs. If nobody asks for port 1, nothing changes.
- **Unmounting on a change of the FAT port loses unflushed data.** `IOCTL_FAT_MOUNT_USB` with another port unmounts volume 1 first. Files open on that volume lose what the module did not flush, as with `UMOUNT_USB` today.
- **NAND emulation on port 1 needs the 0x200 mode bit.** A loader must pass `ISFS_MODE_USB | ISFS_MODE_PORT1` (0x200) in `ISFS_SetMode`. Without the bit, the remount after a fake IOS reload uses port 0, and emuNAND folders can be created on the wrong drive.
- **Open points for a Wii** (attended, section 6):
  - (a) Put a LAN adapter (the official AX88772) and a keyboard in the second socket, then run GX "both ports". The adapter and the keyboard must still reach IOS afterwards (section 7.3).
  - (b) Find out whether IOS sends `IOS_CLOSE` for the PowerPC's fds across a fake IOS reload. That decides whether the module frees the slot of a closed fd without the forget at open.

## 10. Wii test: how to set the port map

Section 6 has the steps and the safety rules. Someone must be at the Wii. Use two scratch drives, never the SanDisk "USB 3.2Gen1". Use `devwii` or `lrwii`, never `prod`, never lrwii slot 249. Get Monty's OK for the slot. To set the port map from the result:

1. Put drive A in socket X only and run `umsbench --port=1`. If port 1 answers, `{ 0, 1 }` is right.
2. Suppose port 1 finds no drive in either socket, but the drive answers on `--port=0` in the other socket. Then change `ums_root_port` in `source/ehci-module/tinyehci/usbstorage.c` from `{ 0, 1 }` to `{ 0, 3 }`, rebuild and repeat. Record the root port of each socket here.
3. USBS (base 58): record whether the drive order follows the socket (steps 3 and 6 of section 6).
