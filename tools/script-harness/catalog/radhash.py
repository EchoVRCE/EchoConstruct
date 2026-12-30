POLY = 0x95AC9329AC4BC9B5
MASK = 0xFFFFFFFFFFFFFFFF

_TABLE = []
for i in range(256):
    r = 0
    for bit in range(7, -1, -1):
        if (i >> bit) & 1:
            r ^= POLY
        r = (r << 1) & MASK
    _TABLE.append(r)


def rad_hash(s):
    """SR-HASH-RADHASH: RAD CRC-64, case-insensitive, input byte SIGN-EXTENDED."""
    h = MASK
    for ch in s:
        b = ord(ch)
        c = b if b < 0x80 else (b - 0x100) & MASK  # signed char, sign-extended to u64
        if 0x41 <= b <= 0x5A:
            c = (c + 0x20) & MASK
        h = (c ^ _TABLE[(h >> 56) & 0xFF]) ^ ((h << 8) & MASK)
        h &= MASK
    return h


def stem(s):
    return "0x%016X" % rad_hash(s)


if __name__ == "__main__":
    anchors = {
        "CGInstancedModelResourceWin10gpu": 0xE7A8AB5CEAEF49CB,
        "cgtextureresourceWin10gpu": 0xBEAC1969CB7B8861,
    }
    bad = 0
    for name, want in anchors.items():
        got = rad_hash(name)
        ok = got == want
        bad += 0 if ok else 1
        print("%-40s got 0x%016X want 0x%016X  %s" % (name, got, want, "OK" if ok else "MISMATCH"))
    raise SystemExit(1 if bad else 0)
