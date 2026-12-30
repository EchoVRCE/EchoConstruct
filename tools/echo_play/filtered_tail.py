"""The only sanctioned way to look at launch runner or game output: the last lines of a file, deny-filtered.

    python tools/echo_play/filtered_tail.py <file> [-n 40] [--match TEXT ...] [--allow <allowlist.txt>]

Every line holding a token of privacy_deny.txt (case-insensitive) is withheld, whatever else is asked. A file
named game.log is read only through an allow-list (--allow, the runner's allowlist.txt): a line must hold one
of its entries (case-sensitive) to be shown. --match keeps only lines holding one of the texts. Prints how
many lines were withheld, never what they said.
"""
import os
import sys

DENY_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "privacy_deny.txt")


def deny_tokens(path=DENY_FILE):
    with open(path, encoding="utf-8") as f:
        tokens = [t.strip().lower() for t in f if t.strip() and not t.startswith("#")]
    if not tokens:
        raise SystemExit("filtered_tail: %s lists no tokens" % path)
    return tokens


def denied(line, tokens):
    lower = line.lower()
    return any(t in lower for t in tokens)


def read_allow(path):
    with open(path, encoding="utf-8") as f:
        return [a.rstrip("\r\n") for a in f if a.strip() and not a.startswith("#")]


def filtered_tail(path, count=40, match=(), allow=None, tokens=None):
    """(lines shown, lines withheld) for the last `count` lines that pass."""
    tokens = deny_tokens() if tokens is None else tokens
    if os.path.basename(path).lower() == "game.log" and not allow:
        raise SystemExit("filtered_tail: game.log is read only through an allow-list (--allow <allowlist.txt>)")
    kept, withheld = [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if allow and not any(a in line for a in allow):
                continue
            if match and not any(m in line for m in match):
                continue
            if denied(line, tokens):
                withheld += 1
                continue
            kept.append(line)
    return kept[-count:] if count > 0 else kept, withheld


def main(argv):
    count, match, allow, files = 40, [], None, []
    it = iter(argv)
    for a in it:
        if a == "-n":
            count = int(next(it))
        elif a == "--match":
            match.append(next(it))
        elif a == "--allow":
            allow = read_allow(next(it))
        else:
            files.append(a)
    if len(files) != 1:
        print(__doc__)
        return 2
    lines, withheld = filtered_tail(files[0], count, match, allow)
    for line in lines:
        print(line)
    print("filtered_tail: %d line(s) shown, %d withheld by the deny filter" % (len(lines), withheld))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
