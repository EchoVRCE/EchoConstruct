Test-only signing keys made by tools/make_key_fixtures.py. Not anyone's key; never packaged.
minisign_small.key password: fixture password small
minisign_default.key password: fixture password default (minisign's default limits, 1 GiB)
minisign_bigmem.key / minisign_bigops.key: memlimit 2^63 / opslimit 2^63, refused before any allocation
minisign_badsum.key: minisign_plain.key with one checksum bit flipped
