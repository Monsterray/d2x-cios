#!/usr/bin/env python3
"""mkwork.py WORKDIR : make the harness's input files, the seeded SD image and expect.json.

Deterministic (fixed seed), so a failing run can be repeated. The sizes cover: less
than a sector, an odd length, a few sectors, many sectors (a multi-block command
split over several requests), and a length that is not a multiple of the sector.
FAT_SIZE_MB and FAT_SPC (sectors per cluster) change the image.
"""
import hashlib, json, os, random, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fatimg

work = sys.argv[1]
rnd = random.Random(0xD2D2)
seed = {"TINY.BIN": 100, "ODD.BIN": 1001, "SMALL.BIN": 3000, "MID.BIN": 200000, "DEL.BIN": 5000}
write = {"NEW1.BIN": 96000, "NEW2.BIN": 40000, "ONE.BIN": 1}
os.makedirs(os.path.join(work, "in"), exist_ok=True)
os.makedirs(os.path.join(work, "seed"), exist_ok=True)
specs, read = [], {}
for name, size in seed.items():
    data = rnd.randbytes(size)
    p = os.path.join(work, "seed", name); open(p, "wb").write(data)
    specs.append("%s=%s" % (name, p)); read[name] = hashlib.sha1(data).hexdigest()
for name, size in write.items():
    open(os.path.join(work, "in", name), "wb").write(rnd.randbytes(size))
fatimg.make(os.path.join(work, "sd.img"), int(os.environ.get("FAT_SIZE_MB", "100")), specs,
            int(os.environ.get("FAT_SPC", "1")))
json.dump({"read": read, "write": write, "delete": "DEL.BIN"}, open(os.path.join(work, "expect.json"), "w"))
print("seeded sd.img: %s" % ", ".join("%s(%d)" % kv for kv in seed.items()))
