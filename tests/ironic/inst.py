#!/usr/bin/env python3
"""Run in WSL with PYTHONPATH=pyronic:stubs. inst.py SLOT BUILTDIR : replace /title/00000001/<slot>/content/* with BUILTDIR/{title.tmd,*.app} (via /dev/fs)."""
import sys, os
from struct import pack, unpack
from pyronic.client import *
from pyronic.ios import Patches
slot = int(sys.argv[1]); src = sys.argv[2]
base = '/title/00000001/%08x/content' % slot
ipc = IPCClient()
ipc.disable_ppc_protections()
print('ISFS_Permissions applied:', ipc.guest_patch(Patches.ISFS_Permissions))
fs = ipc.IOSOpen('/dev/fs'); print('fs', fs)
def name(p):
    h = ipc.alloc_raw(0x40); h.write(p.encode() + b'\0'); return h
def readdir(p):
    mc = ipc.alloc_raw(4); mc.write(pack('>L', 200)); rn = ipc.alloc_raw(13*200); rc = ipc.alloc_raw(4)
    r = ipc.IOSIoctlv(fs, FS.ReadDir, 'dd:dd', name(p), mc, rn, rc)
    if r != 0: return r
    n = unpack('>L', rc.read(4, 0))[0]; raw = rn.read(13*n+13, 0); out = []; off = 0
    for _ in range(n):
        e = raw.index(b'\0', off); out.append(raw[off:e].decode()); off = e+1
    return out
ls = readdir(base); print('existing', ls)
if isinstance(ls, int):
    sys.exit('readdir failed %d' % ls)
for f in ls:
    r = ipc.IOSIoctl(fs, FS.Delete, name(base + '/' + f), ipc.alloc_raw(0)); print('delete', f, r)
    assert r == 0
files = ['title.tmd'] + sorted(f for f in os.listdir(src) if f.endswith('.app'))
for f in files:
    data = open(os.path.join(src, f), 'rb').read(); p = base + '/' + f
    cs = ipc.alloc_raw(0x4a); cs.write(pack('>LH64sBBBB', 0, 0, p.encode(), 0, 3, 3, 0))
    r = ipc.IOSIoctl(fs, FS.CreateFile, cs, ipc.alloc_raw(0)); assert r == 0, ('create', f, r)
    fd = ipc.IOSOpen(p, 2); assert fd >= 0, ('open', f, fd)
    buf = ipc.alloc_raw(len(data))
    for o in range(0, len(data), 8000): buf.write(data[o:o+8000], o)
    r = ipc.IOSWrite(fd, buf, len(data)); assert r == len(data), ('write', f, r)
    ipc.IOSClose(fd)
    # read back
    fd = ipc.IOSOpen(p, 1); rb = ipc.alloc_raw(len(data)); r = ipc.IOSRead(fd, rb, len(data)); ipc.IOSClose(fd)
    back = b''.join(rb.read(min(4096, len(data)-o), o) for o in range(0, len(data), 4096))
    print('wrote', f, len(data), 'readback', 'OK' if r == len(data) and back == data else 'MISMATCH %d' % r)
print('final', readdir(base))
ipc.IOSClose(fs); ipc.shutdown()
