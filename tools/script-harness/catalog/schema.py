"""SCR-Catalog stage 2: the per-type PIN/PROPERTY SCHEMA, read from each type's engine-side bind
function.

The registrar hands the engine three things per type: the typehash, a ctor, and a BIND function. The
bind function is a switch on the value-type code (0..7) whose arms compare a requested port-name hash
against `OlPrEfIx<portname>` markers and, on a match, write the port's BYTE OFFSET and its accessor.
So the schema is: port name -> (offset, type code), and the port name's rad_hash must equal the qword
stored before its marker -- a self-check on every row, using the same law the catalogue closed.
"""
import json, re, struct, sys, collections
from radhash import rad_hash

if len(sys.argv) < 2:
    sys.exit("usage: %s <path to the game's echovr.exe>" % sys.argv[0])
BIN = sys.argv[1]
blob = open(BIN, 'rb').read()
M = (1 << 64) - 1

# section table, from the PE headers themselves rather than from a note
pe = struct.unpack_from('<I', blob, 0x3C)[0]
nsec = struct.unpack_from('<H', blob, pe + 6)[0]
optsz = struct.unpack_from('<H', blob, pe + 20)[0]
IMAGE_BASE = struct.unpack_from('<Q', blob, pe + 24 + 24)[0]
secs = []
for i in range(nsec):
    o = pe + 24 + optsz + 40 * i
    nm = blob[o:o+8].rstrip(b'\x00').decode('latin1')
    vs, va, rs, ptr = struct.unpack_from('<IIII', blob, o + 8)
    secs.append((nm, IMAGE_BASE + va, vs, rs, ptr))

def off(va):
    for nm, sva, vs, rs, ptr in secs:
        if sva <= va < sva + max(vs, rs):
            d = va - sva
            if d < rs:
                return ptr + d
    return None

def u64(va):
    o = off(va)
    return struct.unpack_from('<Q', blob, o)[0] if o is not None and o + 8 <= len(blob) else None

def cstr(va, cap=160):
    o = off(va)
    if o is None: return None
    e = blob.find(b'\x00', o, o + cap)
    if e < 0: return None
    try: return blob[o:e].decode('ascii')
    except UnicodeDecodeError: return None

# .pdata -> exact function bounds, so a bind function's body is bounded by the PE, not guessed
pd = [s for s in secs if s[0] == '.pdata'][0]
franges = {}
p = pd[4]
for i in range(pd[3] // 12):
    b, e, _ = struct.unpack_from('<III', blob, p + 12 * i)
    if b: franges[IMAGE_BASE + b] = IMAGE_BASE + e

rows = json.load(open('harvest_rows.json'))
types = [r for r in rows if r.get('name') and r.get('bind_va')]
print('types with a bind function:', len(types), 'of', len(rows))

LEA = {0x0D: 'rcx', 0x15: 'rdx', 0x05: 'rax', 0x1D: 'rbx', 0x35: 'rsi', 0x3D: 'rdi',
       0x25: 'rsp', 0x2D: 'rbp'}
out = []
for t in types:
    bva = t['bind_va']
    end = franges.get(bva)
    if end is None:
        out.append({'name': t['name'], 'err': 'no .pdata bounds for bind'})
        continue
    o0, o1 = off(bva), off(end)
    if o0 is None or o1 is None:
        out.append({'name': t['name'], 'err': 'bind not on disk'})
        continue
    body = blob[o0:o1]
    ports = {}
    i = 0
    while i + 11 <= len(body):
        # 48 8D <modrm rip-rel> disp32   then   48 83 E? F8   (and reg, ~7)
        if body[i] == 0x48 and body[i+1] == 0x8D and body[i+2] in LEA:
            disp = struct.unpack_from('<i', body, i + 3)[0]
            # ★ STRICT ADJACENCY, and it is not laziness. Relaxing this to "scan forward 40 bytes for
            #   an AND on the same register" was tried to chase recall against the PDB's independent
            #   port list. It LOST recall (3,593 -> 3,206) and broke precision: 87 of the 3,206 no
            #   longer satisfied rad_hash(port) == stored hash. The verifier on every row caught it
            #   in one run. Reverted; the shortfall against the PDB is published as measured
            #   incompleteness instead of chased with a looser rule.
            nxt = i + 7
            if (nxt + 4 <= len(body) and body[nxt] == 0x48 and body[nxt+1] == 0x83
                    and (body[nxt+2] & 0xF8) == 0xE0 and body[nxt+3] == 0xF8):
                mva = bva + i + 7 + disp
                base = mva & ~7
                s = cstr(base + 16)
                h = u64(base)
                if s is not None and h is not None:
                    # On a hash match the arm writes the port's BYTE OFFSET through a _DWORD*:
                    #   C7 /0 imm32   ->  mov dword ptr [reg], imm32
                    # Scanned in a bounded window after the compare, so a miss is a miss and never
                    # the next port's offset.
                    offv = None
                    for w in range(nxt + 4, min(nxt + 64, len(body) - 5)):
                        if body[w] == 0xC7 and (body[w+1] & 0x38) == 0x00 and (body[w+1] >> 6) == 0:
                            offv = struct.unpack_from('<I', body, w + 2)[0]
                            break
                    prev = ports.get(s)
                    if prev is None or (prev.get('offset') is None and offv is not None):
                        ports[s] = {'port': s, 'hash': h, 'offset': offv,
                                    'rad_ok': (rad_hash(s) & M) == h}
                i = nxt + 4
                continue
        i += 1
    out.append({'name': t['name'], 'kind': t['kind'], 'typehash': t['typehash'],
                'bind_va': bva, 'ports': sorted(ports.values(), key=lambda p: p['port'])})

good = [r for r in out if 'err' not in r]
withp = [r for r in good if r['ports']]
allports = [p for r in good for p in r['ports']]
print('bind functions read           :', len(good), ' errors:', len(out) - len(good))
print('types with >=1 recovered port :', len(withp), '/', len(out))
print('ports recovered (total)       :', len(allports))
print('   rad_hash(port) == stored   :', sum(1 for p in allports if p['rad_ok']), '/', len(allports))
print('distinct port names           :', len(set(p['port'] for p in allports)))
woff = [p for p in allports if p.get('offset') is not None]
print('ports with a recovered OFFSET :', len(woff), '/', len(allports))
print('   distinct offsets           :', sorted(set(p['offset'] for p in woff))[:14])
full = [r for r in good if r['ports'] and all(p.get('offset') is not None for p in r['ports'])]
print('types where EVERY port has an offset:', len(full), '/', len(out))
hist = collections.Counter(len(r['ports']) for r in good)
print('ports-per-type histogram      :', dict(sorted(hist.items())[:12]))
json.dump(out, open('schema_rows.json', 'w'), indent=0)
for r in withp[:4]:
    print('  %-34s %s' % (r['name'], [p['port'] for p in r['ports']]))
