"""Writes the test-only signing keys signkey_tests imports (CDN_UPLOAD_DESIGN Rev 3a R3.9.4, audit F4). Never real keys.

    python tools/make_key_fixtures.py [out dir]      (needs PyNaCl; default out: tests/cdn/fixtures/keys)

The encrypted keys are made the way minisign makes them: PyNaCl's nacl.pwhash.scrypt.kdf, which maps opslimit/memlimit
to N/r/p by its own port of libsodium's pickparams and runs libsodium's scrypt. minisign_default.key uses minisign's
default limits (N = 2^20, r = 8, p = 1, 1 GiB), so our reading of that mapping is checked against another one.
Every seed, key id and salt is a hash of a fixed label, so a re-run writes the same bytes.
"""
import base64
import hashlib
import struct
import sys
from pathlib import Path

import nacl.pwhash.scrypt as nacl_scrypt
import nacl.signing

OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "tests" / "cdn" / "fixtures" / "keys"

PASSWORD_SMALL = "fixture password small"
PASSWORD_DEFAULT = "fixture password default"


def label_bytes(label, size):
    return hashlib.shake_256(("echo key fixture: " + label).encode()).digest(size)


def key_material(label):
    seed = label_bytes(label + " seed", 32)
    keynum = label_bytes(label + " keynum", 8)
    return seed, keynum, nacl.signing.SigningKey(seed).verify_key.encode()


def public_file(keynum, pk):
    return ("untrusted comment: minisign public key " + keynum[::-1].hex().upper() + "\n" +
            base64.b64encode(b"Ed" + keynum + pk).decode() + "\n")


def minisign_secret(label, password=None, opslimit=0, memlimit=0, stream=None, break_checksum=False):
    seed, keynum, pk = key_material(label)
    sk = seed + pk
    checksum = hashlib.blake2b(b"Ed" + keynum + sk, digest_size=32).digest()
    if break_checksum:
        checksum = bytes([checksum[0] ^ 1]) + checksum[1:]
    keynum_sk = keynum + sk + checksum
    salt = label_bytes(label + " salt", 32)
    kdf = b"\0\0"
    if password is not None:
        kdf = b"Sc"
        if stream is None:
            stream = nacl_scrypt.kdf(104, password.encode(), salt, opslimit=opslimit, memlimit=memlimit)
        keynum_sk = bytes(a ^ b for a, b in zip(keynum_sk, stream))
    blob = b"Ed" + kdf + b"B2" + salt + struct.pack("<QQ", opslimit, memlimit) + keynum_sk
    assert len(blob) == 158
    comment = "minisign encrypted secret key" if password is not None else "minisign secret key"
    return "untrusted comment: " + comment + "\n" + base64.b64encode(blob).decode() + "\n", public_file(keynum, pk)


def write(name, text):
    (OUT / name).write_bytes(text.encode() if isinstance(text, str) else text)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    seed, keynum, pk = key_material("seed")
    write("seed.key", b"ECSEED01" + keynum + seed)
    write("seed.pub", public_file(keynum, pk))

    secret, public = minisign_secret("plain")
    write("minisign_plain.key", secret)
    write("minisign_plain.pub", public)
    secret, _ = minisign_secret("plain", break_checksum=True)
    write("minisign_badsum.key", secret)

    secret, public = minisign_secret("small", PASSWORD_SMALL, nacl_scrypt.OPSLIMIT_MIN, nacl_scrypt.MEMLIMIT_MIN)
    write("minisign_small.key", secret)
    write("minisign_small.pub", public)
    secret, public = minisign_secret("default", PASSWORD_DEFAULT, nacl_scrypt.OPSLIMIT_SENSITIVE, nacl_scrypt.MEMLIMIT_SENSITIVE)
    write("minisign_default.key", secret)
    write("minisign_default.pub", public)

    # Limits no minisign key has; the bytes are never decrypted, so the stream is any 104 bytes.
    noise = label_bytes("noise", 104)
    write("minisign_bigmem.key", minisign_secret("bigmem", PASSWORD_SMALL, nacl_scrypt.OPSLIMIT_SENSITIVE, 1 << 63, noise)[0])
    write("minisign_bigops.key", minisign_secret("bigops", PASSWORD_SMALL, 1 << 63, nacl_scrypt.MEMLIMIT_SENSITIVE, noise)[0])

    write("README.txt", "Test-only signing keys made by tools/make_key_fixtures.py. Not anyone's key; never packaged.\n"
                        "minisign_small.key password: " + PASSWORD_SMALL + "\n"
                        "minisign_default.key password: " + PASSWORD_DEFAULT + " (minisign's default limits, 1 GiB)\n"
                        "minisign_bigmem.key / minisign_bigops.key: memlimit 2^63 / opslimit 2^63, refused before any allocation\n"
                        "minisign_badsum.key: minisign_plain.key with one checksum bit flipped\n")


if __name__ == "__main__":
    main()
