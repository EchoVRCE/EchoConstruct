#!/usr/bin/env python3
"""Write a C/C++ source file from another FILE, byte for byte, and prove it landed.

    python tools/write_source.py <source-file> <dest-path>

Why this exists: authoring C++ through a shell heredoc silently mangles backslash escapes in this
environment -- `\\n` inside a string literal arrives as a real newline, which is an unterminated
literal and a compile error a hundred lines from where it was introduced. Reading from a file cannot
mangle anything, so this refuses stdin outright; the fix is only a fix if the broken route is closed.

Two guards, both of which have caught real damage:
  * the unterminated-literal scan below is exactly the shape heredoc mangling produces;
  * the write is read back and compared, because a tool reporting success is not a file on disk.
"""

import hashlib
import pathlib
import sys

CXX = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc", ".ipp"}


def unterminated_literal(text):
    """Return (line_no, kind) for the first literal a newline runs into, else None."""
    i, line, n = 0, 1, len(text)
    while i < n:
        c = text[i]
        if c == "\n":
            line += 1
            i += 1
        elif text.startswith("//", i):
            i = text.find("\n", i)
            if i < 0:
                return None
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                return (line, "block comment")
            line += text.count("\n", i, end)
            i = end + 2
        elif c == "R" and text.startswith('R"', i):
            open_paren = text.find("(", i + 2)
            if open_paren < 0 or open_paren - (i + 2) > 16:
                return (line, "raw string")
            close = ")" + text[i + 2:open_paren] + '"'
            end = text.find(close, open_paren)
            if end < 0:
                return (line, "raw string")
            line += text.count("\n", i, end)
            i = end + len(close)
        elif c == "'" and i and (text[i - 1].isalnum() or text[i - 1] == "_"):
            i += 1          # a digit separator (1'000'000), not a character literal
        elif c in ('"', "'"):
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == "\n":
                    return (line, "string" if c == '"' else "character")
                if text[j] == c:
                    break
                j += 1
            if j >= n:
                return (line, "string" if c == '"' else "character")
            i = j + 1
        else:
            i += 1
    return None


def main(argv):
    if len(argv) != 3 or argv[1] == "-":
        print(__doc__.strip())
        print("\nREFUSED: the source must be a real file. stdin is the route that mangles escapes.")
        return 2

    src, dst = pathlib.Path(argv[1]), pathlib.Path(argv[2])
    if not src.is_file():
        print("REFUSED: no such source file: %s" % src)
        return 2
    data = src.read_bytes()

    if dst.suffix.lower() in CXX:
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError as e:
            print("REFUSED: %s is not valid UTF-8 (%s)" % (src, e))
            return 1
        bad = unterminated_literal(text)
        if bad:
            print("REFUSED: %s line %d -- a newline runs into an unterminated %s." % (src, bad[0], bad[1]))
            print("         That is what heredoc-mangled escapes look like. Fix the source, not this.")
            return 1

    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)
    back = dst.read_bytes()
    if back != data:
        print("FAILED: %s read back %d bytes, wrote %d" % (dst, len(back), len(data)))
        return 1
    print("wrote %s  %d bytes  sha256 %s" % (dst, len(data), hashlib.sha256(data).hexdigest()[:16]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
