# The ironic SD harness

One command boots the real d2x cIOS in the [ironic](https://github.com/shinyquagsire23/ironic) Starlet emulator, reads and writes files on a FAT32 SD image through d2x's FAT module, and compares the image with what it should hold. It prints `RESULT: PASS` or `RESULT: FAIL`.

It exercises the whole SD path d2x ships: FAT module (FatFs) → `cios-lib/sdio.c` → IOS's `/dev/sdio/slot0` → ironic's SDHC model. Dolphin cannot do this: it never runs Starlet code. A later d2x SD module that drives the SDHC directly can run under the same harness.

What it proves is limited to the model. ironic's SDHC and card are written from the SD Host Controller spec and checked against bootmii-reborn's driver; the Wii's controller can differ. A pass here is a necessary condition, not proof for hardware. The model's gaps are in `docs/sd-model-notes.md` in the ironic `sd-hardening` branch.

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

The ironic branch adds fault injection to the SD model (syntax in its `docs/sd-model-notes.md`). Pass it in `IRONIC_ARGS` environment as that note says (for example `IRONIC_SD_FAULT=...`; the variable reaches ironic because `run.sh` does not clear the environment). `sdtest.py` then reports which step failed and how the driver recovered; a hang shows as exit 3.

## Known limits

- ironic runs about 16 times slower than a Wii. A run takes minutes; `MID.BIN` (200 000 bytes) is the biggest read so the test stays short.
- No USB, no disc drive: only the SD path.
- `sd.img` is read by ironic at start and written back when it exits (SIGINT). A crashed ironic can leave the image half written; the run is then a failure.
- The harness checks that `slot0` answers and the capability, host control and clock registers; it does not drive raw SD commands through `slot0` itself.
