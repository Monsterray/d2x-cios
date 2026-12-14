#!/usr/bin/env python3
"""sdtest.py WORKDIR : the PPC side of the ironic SD harness (run by run.sh in WSL).

Talks to a booted d2x cIOS through pyronic. WORKDIR holds what run.sh made:
  expect.json   {"read": {name: sha1 hex}, "write": {name: size}}  what to read and write
  in/NAME       the bytes of every file to write
Writes WORKDIR/sdtest.json (what it read back, results) and prints one line per
check: "PASS name detail" or "FAIL name detail". Exit 0 when all passed.

The path under test is the real one: d2x's FAT module ("fat") reads FAT32 through
cios-lib/sdio.c, which drives IOS's /dev/sdio/slot0, which is the SDHC model in ironic.
"""
import contextlib, hashlib, io, json, os, sys, time
from struct import pack, unpack

from pyronic.client import IPCClient

work = sys.argv[1]
expect = json.load(open(os.path.join(work, "expect.json")))
ipc = IPCClient()
results = []
t0 = time.time()

FAT_MKDIR, FAT_MKFILE, FAT_READDIR, FAT_DELETE, FAT_MOUNT_SD, FAT_UMOUNT_SD = 0x01, 0x02, 0x04, 0x05, 0xF0, 0xF1
CHUNK = 16384     # one IOS_READ/IOS_WRITE; FatFs then asks the SD for many sectors at once


def rep(name, ok, detail=""):
    results.append((name, bool(ok), detail))
    print("%s %-28s %s  [%.0fs]" % ("PASS" if ok else "FAIL", name, detail, time.time() - t0), flush=True)


def quiet(f, *a, **k):
    """pyronic prints every request; keep the harness output readable."""
    with contextlib.redirect_stdout(io.StringIO()):
        return f(*a, **k)


def cstr(s, size=0x40):
    h = ipc.alloc_raw(max(size, len(s) + 1)); h.write(s.encode() + b"\0"); return h


def ioctlv(fd, cmd, fmt, *a):
    return quiet(ipc.IOSIoctlv, fd, cmd, fmt, *a)


def wait_open(path, secs=300):
    end = time.time() + secs
    while True:
        fd = quiet(ipc.IOSOpen, path)
        if fd >= 0 or time.time() > end:
            return fd
        time.sleep(3)


def read_file(path):
    fd = quiet(ipc.IOSOpen, "fat" + path, 1)
    if fd < 0:
        return fd, b""
    buf = ipc.alloc_raw(CHUNK); out = b""
    while True:
        n = quiet(ipc.IOSRead, fd, buf, CHUNK)
        if n <= 0:
            break
        out += b"".join(buf.read(min(4096, n - o), o) for o in range(0, n, 4096))
        if n < CHUNK:
            break
    quiet(ipc.IOSClose, fd)
    return 0, out


def write_file(path, data):
    r = ioctlv(fat, FAT_MKFILE, "d", cstr(path))
    if r != 0:
        return "mkfile r=%d" % r
    fd = quiet(ipc.IOSOpen, "fat" + path, 2)
    if fd < 0:
        return "open r=%d" % fd
    buf = ipc.alloc_raw(CHUNK)
    for o in range(0, len(data), CHUNK):
        part = data[o:o + CHUNK]
        for k in range(0, len(part), 4096):
            buf.write(part[k:k + 4096], k)
        n = quiet(ipc.IOSWrite, fd, buf, len(part))
        if n != len(part):
            quiet(ipc.IOSClose, fd)
            return "write at %d r=%d" % (o, n)
    quiet(ipc.IOSClose, fd)
    return None


def hc_read(fd, reg, size=4):
    q = ipc.alloc_raw(24); q.write(pack(">6I", reg, 0, 0, size, 0, 0)); out = ipc.alloc_raw(4)
    r = quiet(ipc.IOSIoctl, fd, 2, q, out)
    return r, unpack(">I", out.read(4))[0]


try:
    # 1. the IOS under test is d2x and the modules are up
    ml = wait_open("/dev/mload", 120)
    rep("open /dev/mload", ml >= 0, "fd=%d" % ml)
    global_fat = wait_open("fat", 300)
    rep("open fat (FAT module)", global_fat >= 0, "fd=%d" % global_fat)
    if global_fat < 0:
        raise SystemExit
    fat = global_fat

    # 2. the controller before d2x touches it, through /dev/sdio/slot0 itself (IOS lets one fd have the
    #    slot, so this is closed before the FAT module opens it)
    s0 = quiet(ipc.IOSOpen, "/dev/sdio/slot0")
    rep("open /dev/sdio/slot0", s0 >= 0, "fd=%d" % s0)
    if s0 >= 0:
        r, caps = hc_read(s0, 0x40)
        rep("SDHC capabilities (0x40)", r == 0 and caps != 0, "r=%d caps=%08x" % (r, caps))
        r, hc = hc_read(s0, 0x28, 1)
        rep("host control (0x28)", r == 0, "r=%d value=%02x" % (r, hc & 0xff))
        r, clk = hc_read(s0, 0x2C, 2)
        rep("clock control (0x2c)", r == 0, "r=%d value=%04x" % (r, clk & 0xffff))
        quiet(ipc.IOSClose, s0)

    # 3. mount the SD card: FAT module -> sdio.c -> /dev/sdio/slot0 -> SDHC model (INIT, CMD2/3/7/16/ACMD6, ...)
    r = ioctlv(fat, FAT_MOUNT_SD, "i", 0xFFFFFFFF)
    rep("mount SD (partition scan)", r == 0, "r=%d" % r)
    if r != 0:
        raise SystemExit

    # 4. directory listing of the root
    cnt = ipc.alloc_raw(4)
    r = ioctlv(fat, FAT_READDIR, "d:d", cstr("/"), cnt)
    n = unpack(">I", cnt.read(4))[0]
    rep("readdir / (count)", r == 0 and n >= len(expect["read"]), "r=%d entries=%d" % (r, n))

    # 5. read files the host put on the image (multi-sector reads, DMA, big and small)
    got = {}
    for name, sha in expect["read"].items():
        t = time.time()
        r, data = read_file("/" + name)
        got[name] = hashlib.sha1(data).hexdigest()
        rep("read /" + name, r == 0 and got[name] == sha, "r=%d bytes=%d %.1f KiB/s(emulated wall)" % (
            r, len(data), len(data) / 1024 / max(time.time() - t, 0.001)))

    # 6. write files (multi-sector writes, FAT chain growth), read them back through the module
    for name in expect["write"]:
        data = open(os.path.join(work, "in", name), "rb").read()
        err = write_file("/" + name, data)
        rep("write /" + name, err is None, "%d bytes%s" % (len(data), "" if err is None else ", " + err))
        if err is None:
            r, back = read_file("/" + name)
            rep("readback /" + name, r == 0 and back == data, "r=%d bytes=%d" % (r, len(back)))

    # 7. a directory and a file in it
    r = ioctlv(fat, FAT_MKDIR, "d", cstr("/SUBDIR"))
    rep("mkdir /SUBDIR", r == 0, "r=%d" % r)
    err = write_file("/SUBDIR/INNER.TXT", b"inner file\n" * 100)
    rep("write /SUBDIR/INNER.TXT", err is None, str(err or ""))

    # 8. delete one of the host's files (a FAT and directory update on the card)
    victim = expect.get("delete")
    if victim:
        r = ioctlv(fat, FAT_DELETE, "d", cstr("/" + victim))
        rep("delete /" + victim, r == 0, "r=%d" % r)

    # 9. unmount: flushes FatFs, shuts the SD down; run.sh then compares the image
    r = ioctlv(fat, FAT_UMOUNT_SD, "")
    rep("unmount SD", r >= 0, "r=%d (1: the module shut the SD down)" % r)
except SystemExit:
    pass
except Exception:
    import traceback; traceback.print_exc()
    rep("harness exception", False, "see traceback")
finally:
    json.dump({"read": got if "got" in dir() else {}, "results": results}, open(os.path.join(work, "sdtest.json"), "w"))
    ipc.shutdown()

failed = [r for r in results if not r[1]]
print("SDTEST %s: %d checks, %d failed" % ("PASS" if results and not failed else "FAIL", len(results), len(failed)))
sys.exit(0 if results and not failed else 1)
