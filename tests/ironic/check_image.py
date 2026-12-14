#!/usr/bin/env python3
"""check_image.py WORKDIR IMG : after the ironic run, compare the SD image with what the run should have left.

Reads the FAT32 volume on the host (fatimg.py, independent of the d2x FAT module) and checks:
  - every file the PPC side wrote is on the image, byte for byte (WORKDIR/in/NAME)
  - every file the host seeded is still there and unchanged, except the one deleted
  - the sub-directory file is there
  - fsck.fat finds no errors
Prints PASS/FAIL lines; exit 0 when everything passed.
"""
import hashlib, json, os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fatimg

work, img = sys.argv[1], sys.argv[2]
expect = json.load(open(os.path.join(work, "expect.json")))
bad = 0


def rep(name, ok, detail=""):
    global bad
    bad += not ok
    print("%s %-28s %s" % ("PASS" if ok else "FAIL", name, detail))


with open(img, "rb") as f:
    files = {k.upper(): v for k, v in fatimg.Fat32(f).files().items()}

for name in expect["write"]:
    want = open(os.path.join(work, "in", name), "rb").read()
    got = files.get(name.upper())
    rep("image has " + name, got == want, "%s bytes on image, %d expected" % ("no" if got is None else len(got), len(want)))
for name, sha in expect["read"].items():
    if name == expect.get("delete"):
        rep("image lacks deleted " + name, name.upper() not in files)
    else:
        got = files.get(name.upper())
        rep("image kept " + name, got is not None and hashlib.sha1(got).hexdigest() == sha)
rep("image has SUBDIR/INNER.TXT", files.get("SUBDIR/INNER.TXT") == b"inner file\n" * 100)
rc, out = fatimg.fsck(img)
tail = [l for l in out.splitlines() if l.strip() and "less then" not in l and "required minimum" not in l and "problems on some" not in l]
rep("fsck.fat -n", rc == 0, " | ".join(tail[-2:]))
print("IMAGE %s" % ("PASS" if not bad else "FAIL"))
sys.exit(1 if bad else 0)
