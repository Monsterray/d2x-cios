#!/usr/bin/env python3
"""fatimg.py: make and read the FAT32 SD image the ironic harness uses.

    fatimg.py make  IMG SIZE_MB [NAME=SRCFILE ...]   MBR + one FAT32 partition, files in the root (8.3 names)
    fatimg.py ls    IMG
    fatimg.py cat   IMG NAME > out
    fatimg.py fsck  IMG                              fsck.fat -n on the partition (needs dosfstools)

Only what the harness needs: 8.3 names in the root directory, plus a reader that
also follows long-name entries and sub-directories, so it can read back what the
d2x FAT module wrote (FatFs writes long names for anything that is not 8.3).
Files are written with Python's open(..., "wb"): the image is binary, never text mode.
"""
import os, struct, subprocess, sys, tempfile

PART_LBA = 2048          # first sector of the partition, as a PC partitioner leaves it
SECTOR = 512


class Fat32:
    def __init__(self, f, part_lba=PART_LBA):
        self.f = f
        self.base = part_lba * SECTOR
        bs = self.rd(0, 512)
        (self.bps, self.spc, self.rsv, self.nfat) = struct.unpack_from("<HBHB", bs, 11)
        self.fatsz = struct.unpack_from("<I", bs, 36)[0]
        self.root = struct.unpack_from("<I", bs, 44)[0]
        self.total = struct.unpack_from("<H", bs, 19)[0] or struct.unpack_from("<I", bs, 32)[0]
        self.data0 = self.rsv + self.nfat * self.fatsz
        self.ncl = (self.total - self.data0) // self.spc
        assert self.bps == SECTOR and bs[510:512] == b"\x55\xaa", "not a FAT32 volume"

    def rd(self, sec, n):
        self.f.seek(self.base + sec * SECTOR); return self.f.read(n)

    def wr(self, sec, data):
        self.f.seek(self.base + sec * SECTOR); self.f.write(data)

    def fat(self, c):
        return struct.unpack("<I", self._fat_raw(c))[0] & 0x0FFFFFFF

    def _fat_raw(self, c):
        off = self.rsv * SECTOR + c * 4
        self.f.seek(self.base + off); return self.f.read(4)

    def set_fat(self, c, v):
        for k in range(self.nfat):
            self.f.seek(self.base + (self.rsv + k * self.fatsz) * SECTOR + c * 4)
            self.f.write(struct.pack("<I", v))

    def chain(self, c):
        out = []
        while 2 <= c < 0x0FFFFFF8:
            out.append(c); c = self.fat(c)
            assert len(out) <= self.ncl, "FAT chain loop"
        return out

    def cluster(self, c):
        return self.rd(self.data0 + (c - 2) * self.spc, self.spc * SECTOR)

    def read_chain(self, c, size=None):
        data = b"".join(self.cluster(k) for k in self.chain(c))
        return data if size is None else data[:size]

    def entries(self, c):
        """Yield (name, attr, first_cluster, size) of a directory, long names joined."""
        raw = self.read_chain(c); lfn = []
        for o in range(0, len(raw), 32):
            e = raw[o:o + 32]
            if e[0] == 0: break
            if e[0] == 0xE5: lfn = []; continue
            if e[11] == 0x0F:
                part = e[1:11] + e[14:26] + e[28:32]
                lfn.insert(0, part.decode("utf-16-le").split("\0")[0].split("￿")[0]); continue
            if e[11] & 0x08: lfn = []; continue    # volume label
            if lfn: name = "".join(lfn)
            else:
                n, x = e[0:8].decode("ascii").rstrip(), e[8:11].decode("ascii").rstrip()
                name = n + ("." + x if x else "")
            lfn = []
            cl = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
            yield name, e[11], cl, struct.unpack_from("<I", e, 28)[0]

    def walk(self, c=None, prefix=""):
        """Yield (path, size, first_cluster) of every file, depth first."""
        for name, attr, cl, size in self.entries(self.root if c is None else c):
            if name in (".", ".."): continue
            if attr & 0x10: yield from self.walk(cl, prefix + name + "/")
            else: yield prefix + name, size, cl

    def files(self):
        return {p: self.read_chain(cl, size) if size else b"" for p, size, cl in self.walk()}

    # --- writer (root directory, 8.3 names, used to seed an image) ---
    def alloc(self, n):
        got, c = [], 2
        while len(got) < n:
            assert c < self.ncl + 2, "image full"
            if self.fat(c) == 0: got.append(c)
            c += 1
        for a, b in zip(got, got[1:] + [0x0FFFFFFF]): self.set_fat(a, b)
        return got

    def add_root_file(self, name83, data):
        n, _, x = name83.upper().partition(".")
        ent = bytearray(32)
        ent[0:11] = n.ljust(8).encode() + x.ljust(3).encode(); ent[11] = 0x20
        cl = self.alloc(-(-len(data) // (self.spc * SECTOR))) if data else []
        struct.pack_into("<H", ent, 20, (cl[0] >> 16) if cl else 0)
        struct.pack_into("<H", ent, 26, (cl[0] & 0xFFFF) if cl else 0)
        struct.pack_into("<I", ent, 28, len(data))
        csz = self.spc * SECTOR
        for i, c in enumerate(cl):
            self.wr(self.data0 + (c - 2) * self.spc, data[i * csz:(i + 1) * csz].ljust(csz, b"\0"))
        for c in self.chain(self.root):
            raw = bytearray(self.cluster(c))
            for o in range(0, len(raw), 32):
                if raw[o] in (0, 0xE5):
                    raw[o:o + 32] = ent
                    self.wr(self.data0 + (c - 2) * self.spc, bytes(raw)); return
        raise SystemExit("root directory full")


def make(path, size_mb, files, spc=8):
    total = size_mb * 1024 * 1024 // SECTOR
    plen = total - PART_LBA
    with open(path, "wb") as f: f.truncate(total * SECTOR)
    with tempfile.NamedTemporaryFile(suffix=".part", delete=False) as t: tp = t.name
    try:
        with open(tp, "wb") as f: f.truncate(plen * SECTOR)
        subprocess.run(["mkfs.fat", "-F", "32", "-s", str(spc), "-n", "D2XTEST", tp], check=True, stdout=subprocess.DEVNULL)
        with open(tp, "rb") as s, open(path, "r+b") as d:
            d.seek(PART_LBA * SECTOR); d.write(s.read())
    finally:
        os.unlink(tp)
    mbr = bytearray(512)
    struct.pack_into("<I", mbr, 440, 0xD2D2D2D2)
    mbr[446:462] = struct.pack("<B3sB3sII", 0x00, b"\x00\x00\x00", 0x0C, b"\xfe\xff\xff", PART_LBA, plen)
    mbr[510:512] = b"\x55\xaa"
    with open(path, "r+b") as d:
        d.write(mbr)
        fs = Fat32(d)
        for spec in files:
            name, _, src = spec.partition("=")
            fs.add_root_file(name, open(src, "rb").read())


def fsck(path):
    with open(path, "rb") as f:
        f.seek(PART_LBA * SECTOR); data = f.read()
    with tempfile.NamedTemporaryFile(suffix=".part", delete=False) as t:
        t.write(data); tp = t.name
    try:
        r = subprocess.run(["fsck.fat", "-n", tp], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr
    finally:
        os.unlink(tp)


if __name__ == "__main__":
    cmd = sys.argv[1]
    if cmd == "make": make(sys.argv[2], int(sys.argv[3]), sys.argv[4:], int(os.environ.get("FAT_SPC", "8")))
    elif cmd == "ls":
        with open(sys.argv[2], "rb") as f:
            for p, d in sorted(Fat32(f).files().items()): print("%8d  %s" % (len(d), p))
    elif cmd == "cat":
        with open(sys.argv[2], "rb") as f: sys.stdout.buffer.write(Fat32(f).files()[sys.argv[3]])
    elif cmd == "fsck":
        rc, out = fsck(sys.argv[2]); print(out); sys.exit(rc)
    else: sys.exit(__doc__)
