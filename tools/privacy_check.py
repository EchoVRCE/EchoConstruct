"""Fails when the tree carries anything that identifies a developer or an account.

Scans every tracked file plus the untracked, not-ignored notes (what a commit or a push
could carry) for:
  user-name     the names of the Windows user and of this PC (from the environment, plus one term per line in
                <git common dir>/privacy_terms, a local file git can never commit); ASCII and UTF-16
  profile-path  C:\\Users\\<name>\\... or /c/Users/<name>/... other than the <USER> placeholder
  ovr-id        the Oculus user-id path, ovr-org\\<digits> or ovr-org-<digits>
  url-userinfo  scheme://user:password@host
  url-param     a URL query carrying an account, auth, token, password or id parameter
  url-host      a URL whose host is not in tools/privacy_allow.txt
  secret        password=..., api_key: ..., auth_token=... style assignments
Hits print as path:line and the rule, never the matched text; a file name holding
the user name or the id is itself a hit, printed masked. Exit 1 on any hit.

  python tools/privacy_check.py [--root DIR] [--files F ...] [--term T ...] [--self-test]
  python tools/privacy_check.py --package DIR    every file of a staged release folder
"""
import argparse
import bisect
import fnmatch
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PROFILE_PATH = re.compile(
    r"(?:[A-Za-z]:|(?<![A-Za-z0-9])/(?:mnt/)?[cC])[\\/]{1,4}Users[\\/]{1,4}"
    r"(?!<USER>|%USERNAME%|Public(?![A-Za-z0-9])|Default(?![A-Za-z0-9])|All Users)"
    r"([A-Za-z0-9][A-Za-z0-9._ -]*)", re.I)
OVR_ID = re.compile(r"ovr-org[-_\\/]{1,4}\d{5,}", re.I)
OVR_ID_BYTES = re.compile(rb"ovr-org[-_\\/]{1,4}\d{5,}")
URL = re.compile(r"(?<![A-Za-z0-9+.-])([A-Za-z][A-Za-z0-9+.-]{1,15})://([^\s\"'`<>(){}\[\]|^\\]*)")
SENSITIVE_KEY = re.compile(
    r"(?:discord\w*|user(?:name|id|_id)?|account\w*|auth\w*|\w*token\w*|pass(?:word)?\w*|pwd|secret\w*|"
    r"api_?key|key|sig|signature|session\w*|display_?name|e?mail|login|code)", re.I)
SECRET_KEY_ANY_VALUE = r"password|passwd|pwd|secret|api_?key|access_?token|auth_?token|bearer|discord_?id"
SECRET_KEY_ID_VALUE = r"account_?id|user_?id|auth|token"  # code says token = next_token(); only an id-like value counts
SECRET = re.compile(
    r"(?<![A-Za-z0-9_])(" + SECRET_KEY_ANY_VALUE + "|" + SECRET_KEY_ID_VALUE +
    r")\s*[=:]\s*[\"']?(?![<%$])([A-Za-z0-9_\-./+]{6,})", re.I)


def git(root, *args):
    out = subprocess.run(["git", "-C", str(root), *args], capture_output=True, check=True)
    return out.stdout.decode("utf-8", "surrogateescape")


def scope(root):
    """(every tracked file, the untracked not-ignored notes)."""
    tracked = {f for f in git(root, "ls-files", "-z").split("\0") if f}
    orch_untracked = {f for f in git(root, "ls-files", "-z", "-o", "--exclude-standard", "--", "orch").split("\0") if f}
    return sorted(tracked), sorted(orch_untracked - tracked)


UNTRACKED_TEXT_CAP = 4 << 20


def untracked_text(path):
    """An untracked file is scanned only as text under the cap: launch packages and dumps are not commits in waiting."""
    try:
        if path.stat().st_size > UNTRACKED_TEXT_CAP:
            return False
        with open(path, "rb") as f:
            head = f.read(8192)
    except OSError:
        return False
    return head.startswith((b"\xff\xfe", b"\xfe\xff")) or b"\0" not in head


def local_terms(root):
    terms = []
    for value in (os.environ.get("USERNAME"), os.environ.get("COMPUTERNAME"), Path(os.environ.get("USERPROFILE", "")).name):
        if value:
            terms.append(value)
    try:
        common = Path(git(root, "rev-parse", "--path-format=absolute", "--git-common-dir").strip())
        terms_file = common / "privacy_terms"
        if terms_file.is_file():
            terms += [line.strip() for line in terms_file.read_text(encoding="utf-8").splitlines()]
    except (subprocess.CalledProcessError, OSError):
        pass
    return sorted({t for t in terms if len(t) >= 3 and not t.startswith("#")}, key=str.lower)


class Allow:
    def __init__(self, path):
        self.hosts, self.schemes, self.rules = set(), set(), []
        for raw in Path(path).read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            kind, _, rest = line.partition(" ")
            rest = rest.strip()
            if kind == "host":
                self.hosts.add(rest.lower())
            elif kind == "scheme":
                self.schemes.add(rest.lower())
            elif kind == "allow":
                rule, _, pattern = rest.partition(" ")
                glob, _, regex = pattern.strip().partition(" ")
                self.rules.append((rule, glob, re.compile(regex.strip())))
            else:
                raise ValueError(f"privacy_allow: unknown entry '{kind}'")

    def host_ok(self, host):
        return any(host == h or host.endswith("." + h) for h in self.hosts)

    def excused(self, rule, path, text):
        return any(r == rule and fnmatch.fnmatch(path, glob) and regex.search(text)
                   for r, glob, regex in self.rules)


def url_findings(text, allow):
    for m in URL.finditer(text):
        scheme, rest = m.group(1).lower(), m.group(2)
        if scheme in allow.schemes:
            continue
        authority = re.split(r"[/?#]", rest, maxsplit=1)[0]
        userinfo, at, hostport = authority.rpartition("@")
        if at and ":" in userinfo:
            yield m.start(), "url-userinfo", m.group(0)
        host = (hostport if at else authority).lower()
        host = host[1:host.index("]")] if host.startswith("[") and "]" in host else host.split(":")[0]
        if host and not host.startswith("<") and not allow.host_ok(host):
            yield m.start(), "url-host", m.group(0)
        _, q, query = rest.partition("?")
        if q:
            for pair in query.split("#")[0].split("&"):
                key, eq, value = pair.partition("=")
                if eq and value and not value.startswith("<") and SENSITIVE_KEY.fullmatch(key):
                    yield m.start(), "url-param", m.group(0)
                    break


def scan_bytes(path, data, terms, allow):
    """Returns (line, rule) pairs; the matched text never leaves this function."""
    lowered = data.lower()
    if b"\0" in data[:8192]:
        # Binary (packages, dumps): byte searches only, line 0. Decoding 100 MB packages costs minutes.
        found = [(0, "user-name", "") for term in terms
                 if term.lower().encode("utf-8") in lowered or term.lower().encode("utf-16-le") in lowered]
        found += [(0, "ovr-id", "") for _ in OVR_ID_BYTES.finditer(lowered)]
        return sorted({(line, rule) for line, rule, _ in found})

    text = data.decode("utf-8", "surrogateescape")
    newlines = None

    def line_of(offset):
        nonlocal newlines
        if newlines is None:
            newlines = [m.start() for m in re.finditer("\n", text)]
        return bisect.bisect_left(newlines, offset) + 1

    found = []
    for term in terms:
        for m in re.finditer(re.escape(term), text, re.I):
            found.append((line_of(m.start()), "user-name", ""))
        if term.lower().encode("utf-16-le") in lowered:
            found.append((0, "user-name", ""))
    for m in OVR_ID.finditer(text):
        found.append((line_of(m.start()), "ovr-id", m.group(0)))
    for m in PROFILE_PATH.finditer(text):
        found.append((line_of(m.start()), "profile-path", m.group(0)))
    for offset, rule, matched in url_findings(text, allow):
        found.append((line_of(offset), rule, matched))
    for m in SECRET.finditer(text):
        if re.fullmatch(SECRET_KEY_ANY_VALUE, m.group(1), re.I) or re.search(r"\d{6,}", m.group(2)):
            found.append((line_of(m.start()), "secret", m.group(0)))
    hits = []
    for line, rule, matched in found:
        if rule == "user-name" or not allow.excused(rule, path, matched):
            hits.append((line, rule))
    return sorted(set(hits))


def mask(text, terms):
    for term in terms:
        text = re.sub(re.escape(term), "<USER>", text, flags=re.I)
    return text


def scan(root, files, terms, allow, text_only=()):
    total = 0
    text_only = set(text_only)
    for rel in files:
        p = Path(root) / rel
        shown = mask(rel, terms)
        if shown != rel or OVR_ID.search(rel):
            print(f"PRIVACY  {mask(OVR_ID.sub('ovr-org-<OVR_ID>', shown), terms)}  path-name")
            total += 1
        if rel in text_only and not untracked_text(p):
            continue
        try:
            data = p.read_bytes()
        except OSError:
            continue
        for line, rule in scan_bytes(rel.replace("\\", "/"), data, terms, allow):
            print(f"PRIVACY  {shown}:{line}  {rule}")
            total += 1
    return total


def self_test(allow):
    planted = "zzplanteduser"
    cases = {
        "clean.txt": ("C:\\Users\\<USER>\\AppData %USERPROFILE% rad\\echovr\\users\\ovr-org\\<OVR_ID>\\x\n"
                      "https://github.com/a/b?q=1 ws://127.0.0.1:777/login?auth=<REDACTED>\n", set()),
        "name.txt": (f"saved to the desktop of {planted.upper()}\n", {"user-name"}),
        "name16.bin": (None, {"user-name"}),
        "profile.txt": ("D:/x and C:\\\\Users\\\\someone\\\\AppData\n", {"profile-path"}),
        "gitbash.txt": ("cd /c/Users/someone/src\n", {"profile-path"}),
        "ovr.txt": ("rad\\echovr\\users\\ovr-org\\1234567890123456\\profile.json\n", {"ovr-id"}),
        "url.txt": ("ws://127.0.0.1:777/login?auth=abcdef&displayname=me\n", {"url-param"}),
        "host.txt": ("see https://unlisted.invalid-host.net/page\n", {"url-host"}),
        "userinfo.txt": ("https://bob:hunter2@github.com/x\n", {"url-userinfo"}),
        "secret.txt": ("api_key = 0123456789abcdef\n", {"secret"}),
        "licenses/vendor/LICENSE": ("http://www.apache.org/licenses/\n"
                                    "https://www.apache.org/licenses/LICENSE-2.0\n", set()),
        "THIRD_PARTY_NOTICES.txt": ("http://www.apache.org/licenses/LICENSE-2.0\n", set()),
        "licenses/vendor/NOTICE": ("http://www.apache.org/licenses/other\n", {"url-host"}),
        "docs/apache.md": ("http://www.apache.org/licenses/LICENSE-2.0\n", {"url-host"}),
    }
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, (body, expected) in cases.items():
            data = (b"\0" + f"x {planted} y".encode("utf-16-le")) if body is None else body.encode("utf-8")
            Path(tmp, name).parent.mkdir(parents=True, exist_ok=True)
            Path(tmp, name).write_bytes(data)
            got = {rule for _, rule in scan_bytes(name, data, [planted], allow)}
            if got != expected:
                print(f"FAIL  privacy_check self-test  {name}: expected {sorted(expected)}, got {sorted(got)}")
                failures += 1
    print(f"privacy_check self-test: {'PASS' if failures == 0 else f'FAIL, {failures} cases'} ({len(cases)} cases)")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--files", nargs="+", help="scan these files (relative to --root) instead of the tree")
    parser.add_argument("--skip", nargs="+", default=[], help="top folders to leave out (the pre-push hook scans them all)")
    parser.add_argument("--term", action="append", default=[], help="an extra term to treat as a user name")
    parser.add_argument("--package", help="scan every file under this staged release folder instead of the tree")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    allow = Allow(Path(__file__).resolve().parent / "privacy_allow.txt")
    if args.self_test:
        return 1 if self_test(allow) else 0
    root = Path(args.root)
    terms = sorted(set(local_terms(root)) | set(args.term))   # from the source tree: a package has no git folder
    if args.package:
        root = Path(args.package)
        tracked, untracked = sorted(p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()), []
        if not tracked:
            print(f"privacy_check: FAIL, no files under {mask(str(root), terms)}")
            return 1
    else:
        tracked, untracked = ([], []) if args.files else scope(root)
    files = args.files or [f for f in tracked + untracked if f.split("/")[0] not in args.skip]
    hits = scan(root, files, terms, allow, untracked)
    print(f"privacy_check: {'PASS' if hits == 0 else f'FAIL, {hits} hits'} "
          f"({len(files)} files, {len(terms)} name terms)")
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main())
