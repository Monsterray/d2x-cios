# The ironic SD harness

One command boots the real d2x cIOS in the [ironic](https://github.com/shinyquagsire23/ironic) Starlet emulator, reads and writes files on a FAT32 SD image through d2x's FAT module, and compares the image with what it should hold. It prints `RESULT: PASS` or `RESULT: FAIL`.

It exercises the whole SD path d2x ships: FAT module (FatFs) → `cios-lib/sdio.c` → IOS's `/dev/sdio/slot0` → ironic's SDHC model. Dolphin cannot do this: it never runs Starlet code. A later d2x SD module that drives the SDHC directly can run under the same harness.

What it proves is limited to the model. ironic's SDHC and card are written from the SD Host Controller spec and checked against bootmii-reborn's driver; the Wii's controller can differ. A pass here is a necessary condition, not proof for hardware. The model's gaps are in `docs/sd-model-notes.md` in the ironic `sd-hardening` branch (build `ironic-tui` from that branch: `cargo build --release` in WSL).

## Run it

```
tools/build.sh                       # the release modules, build/d2x-v*/ (needs Docker)
wsl bash tests/ironic/run.sh < /dev/null
```

From Git Bash, set `MSYS_NO_PATHCONV=1` for paths you pass to `wsl`. The script runs in WSL (Ubuntu) and uses `mkfs.fat`, `fsck.fat` (dosfstools), Python 3.9 or newer, and `script`.

Everything private or workstation-specific is an environment variable:

| Variable | Meaning | Default |
|---|---|---|
| `IRONIC_BIN` | the `ironic-tui` binary, built from the `sd-hardening` branch | `$HOME/ironic/target/release/ironic-tui` |
| `IRONIC_PYRONIC` | ironic's `pyronic` folder (the PPC-side Python client) | `$HOME/ironic/pyronic` |
| `IRONIC_DATA` | `boot0.bin`, `otp.bin`, `seeprom.bin` of a Wii (private, never in a repo) | `$HOME/ironic-data` |
| `IRONIC_NAND` | a NAND dump with the base IOS (private). ironic never writes to it: its writes go to `saved-writes` in the run folder | `$IRONIC_DATA/nand.bin` |
| `D2X_BASES` | folder of `IOS56-v5661/{title.tmd,*.app}` taken from that NAND (private) | required |
| `SLOT`, `BASE_IOS`, `BASE_VER`, `CIOS_VER` | slot to build and its base | 249, 56, 5661, 21011 |
| `WORK` | run folder (kept when set) | a new `/tmp/d2x-ironic.*`, removed after a pass |
| `KEEP=1` | keep the run folder | off |
| `TIMEOUT` | seconds for the test phase | 3000 |
| `FAT_SIZE_MB`, `FAT_SPC` | image size and sectors per cluster | 100, 1 |
| `IRONIC_ARGS`, `IRONIC_SD_LOG` | extra ironic arguments; SD model log file | none |

`D2X_BASES` is a folder of base IOS copies, one folder per base named `IOS<slot>-v<TMD version>` (`IOS56-v5661`), each holding `title.tmd` and one `<content id>.app` per content of that TMD. It is the same layout `tools/check_ciosmaps.py` takes as its `bases` argument, and `build_cios.py` checks every content against the TMD's SHA-1 before it patches anything, so a wrong or partial copy fails at once. The folder is a copy of a Wii's own IOS: private, never in a repo, never published.

Where to get one: the base IOS is not in the repository. Take the stock contents of IOS 56 v5661 from a Wii you own (a NAND backup read with its keys, or an update download), and put them in that layout. Two places that look right do not work: `tests/wii/iosdump` covers slots 200-255 only, and reading `/title/00000001/00000038/content` through `/dev/fs` in ironic returns just the slot's own contents (the stock ones live in `/shared1` under hash names). The folder the harness was developed with was made by an earlier session; how is not recorded.

Exit status: 0 pass, 1 a check failed, 2 setup error (the message says what is missing), 3 timeout. One harness at a time: pyronic's socket is `/tmp/ironic-ppc.sock`.

## What it does

1. `build_cios.py` builds slot 249 from the base IOS and the release modules, the way `d2x-cios-installer` does (patches from `build/ciosmaps.xml`, the new contents, a TMD with the signature zeroed and a fill that gives a SHA-1 starting with 0).
2. `mkwork.py` makes `sd.img` (MBR, one FAT32 partition at sector 2048) with five files, and the files to write. Fixed seed, so a failure repeats.
3. Install phase: ironic boots with `--ppc-hle`, `inst.py` replaces `/title/00000001/000000f9/content/*` through `/dev/fs`, ironic stops with SIGINT (it saves the NAND writes).
4. Test phase: ironic boots again, `load_ios.py` loads the slot, `sdtest.py` runs the PPC side: opens `/dev/mload` and `fat`, mounts the SD, opens `/dev/sdio/slot0` and reads the controller's capabilities, host control and clock registers, lists the root, reads every seeded file and compares the SHA-1, writes three files (multi-sector writes, a one-byte file) and reads them back, makes a directory with a file in it, deletes one file, unmounts.
5. After ironic exits, `check_image.py` reads `sd.img` on the host with `fatimg.py` (not the d2x FAT code) and checks every written file byte for byte, that the seeded files are unchanged, that the deleted one is gone, and that `fsck.fat -n` finds no errors.

The install writes only to the emulated NAND copy. It does not touch a console.

## Files

`tests/ironic/`: `run.sh` (the command), `build_cios.py`, `inst.py`, `mkwork.py`, `sdtest.py`, `check_image.py`, `fatimg.py` (FAT32 image maker and reader), `stubs/hexdump.py` (pyronic imports it).

## Fault runs

The ironic branch can inject SD faults (syntax in its `docs/sd-model-notes.md`). Export `IRONIC_SD_FAULT` before `run.sh`; the variable reaches ironic. Quote it: it contains `;`.

```
IRONIC_SD_FAULT='data_crc,cmd=25,count=1' wsl bash tests/ironic/run.sh    # one write CRC error: d2x retries, run still passes
IRONIC_SD_FAULT='data_crc,cmd=25,count=always' ...                         # every write fails: the run fails (writes return -101, about 10 s each)
```

Both were run (2026-12-13): the first logs `data error 0x20 on CMD25` in `sd.log.test` and passes, the second fails the three write checks and leaves the files off the image. A fault counts commands from the first one after ironic starts, install phase included; use `cmd=` and `skip=` so it hits the test phase.

## Known limits

- `/dev/sdio/slot0` lets one file descriptor have the slot (a second open returns -2), so `sdtest.py` reads the capabilities, host control and clock registers through it before the FAT module opens it, and closes it. After the mount only the FAT module has it.
- `sd.img` is written through only with `IRONIC_SD_WRITEBACK=1` (`run.sh` sets it for the test phase). Without it ironic maps the image copy-on-write and every card write is lost at exit.
- `fsck.fat` reports a stale free-cluster count in FSINFO (FatFs does not keep it current); `check_image.py` ignores that one message.

- ironic runs about 16 times slower than a Wii. A run takes about two minutes; `MID.BIN` (200 000 bytes) is the biggest read so the test stays short.
- No USB, no disc drive: only the SD path.
- The harness checks that `slot0` answers and the capability, host control and clock registers; it does not drive raw SD commands through `slot0` itself.
