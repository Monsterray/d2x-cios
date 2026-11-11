"""Make the file set the fatcheck test images hold, and its manifest.

    python3 mkfiles.py STAGEDIR LABEL MANIFEST

Files: a short one, long and accented names (code page 437 letters only, so
FAT32 and exFAT list them alike), a subdirectory, a few MB of pseudo-random
data, and a marker that names the drive. MANIFEST lines: path size crc32hex.
"""
import os
import random
import sys
import zlib

stage, label, manifest = sys.argv[1:4]
rng = random.Random("fatcheck-" + label)


def put(rel, data):
    path = os.path.join(stage, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return rel, len(data), zlib.crc32(data) & 0xFFFFFFFF


files = [
    put("HELLO.TXT", ("hello from drive %s\n" % label).encode()),
    put("DRIVE_%s.TXT" % label, ("this is drive %s\n" % label).encode()),
    put("A long file name with spaces and a few dots.v1.2.txt",
        b"long name %s\n" % label.encode() * 50),
    put("Café über äö.txt", b"accented %s\n" % label.encode()),
    put("root1MB.bin", rng.randbytes(1 << 20)),
    put("sub dir/nested file with a long name.bin", rng.randbytes(3 * (1 << 20) + 123)),
    put("sub dir/deeper/x.txt", b"deep\n"),
    put("sizes/511.bin", rng.randbytes(511)),
    put("sizes/512.bin", rng.randbytes(512)),
    put("sizes/513.bin", rng.randbytes(513)),
    put("sizes/32769.bin", rng.randbytes(32769)),
]
with open(manifest, "w", encoding="utf-8", newline="\n") as f:
    for rel, size, crc in files:
        f.write("%s\t%d\t%08x\n" % (rel, size, crc))
