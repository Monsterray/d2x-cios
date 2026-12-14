"""build_cios.py BASEIOS BASEVER SLOT CIOSVER MAP MODDIR BASESDIR OUTDIR
Builds a d2x cIOS TMD + private contents the way d2x-cios-installer (patchmii.c) does."""
import sys, os, struct, hashlib, xml.etree.ElementTree as ET
base, bver, slot, cver = map(int, sys.argv[1:5]); mp, moddir, basesdir, out = sys.argv[5:9]
bd = os.path.join(basesdir, 'IOS%d-v%d' % (base, bver))
tmd = bytearray(open(bd + '/title.tmd', 'rb').read())
nc = struct.unpack('>H', tmd[0x1DE:0x1E0])[0]
recs = []
for k in range(nc):
    o = 0x1E4 + k * 36
    cid, idx, typ, size = struct.unpack('>IHHQ', tmd[o:o+16]); recs.append([cid, idx, typ, size, bytes(tmd[o+16:o+36])])
root = ET.parse(mp).getroot()
bx = [b for b in root.iter('base') if int(b.get('ios')) == base and int(b.get('version')) == bver][0]
contents = list(bx.findall('content'))
priv = {}  # cid -> data
sha = lambda d: hashlib.sha1(d).digest()
freecid = 0
npat = 0
mods = []
for i, r in enumerate(recs):
    freecid = max(freecid, r[0])
    data = open(bd + '/%08x.app' % r[0], 'rb').read()
    assert sha(data[:r[3]]) == r[4], 'base hash bad %x' % r[0]
    c = contents[i]; assert int(c.get('id'), 16) == r[0], 'map id order'
    ps = c.findall('patch')
    if ps:
        d = bytearray(data)
        for p in ps:
            off = int(p.get('offset'), 16); sz = int(p.get('size'))
            ob = bytes(int(x, 16) for x in p.get('originalbytes').split(',')); nb = bytes(int(x, 16) for x in p.get('newbytes').split(','))
            assert len(ob) == sz == len(nb) and d[off:off+sz] == ob, 'patch mismatch %x@%x' % (r[0], off)
            d[off:off+sz] = nb; npat += 1
        r[4] = sha(bytes(d[:r[3]]))
        if r[2] == 0x8001: r[2] = 1
        priv[r[0]] = bytes(d) + b'\0' * (-len(d) % 16)
for c in contents:
    if c.get('module'): mods.append((c.get('module'), int(c.get('tmdmoduleid')), int(c.get('id'), 16)))
for name, mid, expect in mods:
    freecid += 1; assert freecid == expect, (name, freecid, expect)
    m = open(os.path.join(moddir, name + '.app'), 'rb').read()
    pad = m + b'\0' * (-len(m) % 32)
    n = len(recs)
    if mid < n: recs.append(list(recs[mid]))
    else: mid = n; recs.append(None)
    recs[mid] = [freecid, n, 1, len(pad), sha(pad)]
    priv[freecid] = pad
# header
tmd[0x140:0x140] = b''  # no-op
struct.pack_into('>I', tmd, 0, 0x10001); tmd[4:0x104] = b'\0' * 0x100  # zero signature
struct.pack_into('>Q', tmd, 0x18C, (1 << 32) | slot)
struct.pack_into('>H', tmd, 0x1DC, cver)
body = bytearray(tmd[:0x1E4]); struct.pack_into('>H', body, 0x1DE, len(recs))
for r in recs: body += struct.pack('>IHHQ', *r[:4]) + r[4]
for fill in range(65536):
    struct.pack_into('>H', body, 0x1E2, fill)
    if sha(bytes(body[0x140:]))[0] == 0: break
else: sys.exit('no fill')
os.makedirs(out, exist_ok=True)
open(out + '/title.tmd', 'wb').write(body)
for cid, d in priv.items(): open(out + '/%08x.app' % cid, 'wb').write(d)
print('slot', slot, 'base', base, 'contents', len(recs), 'private', len(priv), 'patches', npat, 'fill', fill, 'tmdsize', len(body))
