"""Fails when a test or tool empties a folder it was handed as an argument without claiming it first.

Usage: check_scratch_claims.py --root <checkout>

Reads every .cpp and .hpp under tests/ and tools/. A path is followed by its first folder from argv or ECHO_TEST_TMP
through assignments and through the functions of the same file, to remove_all or remove_tree. A path passed to
claim_scratch (tests/scratch_guard.hpp) is safe, and so is everything below it. It reads text, not C++: a path that
travels through a struct built elsewhere or through another file is not seen.
"""
import argparse
import re
import sys
from pathlib import Path

NAME = r"[A-Za-z_]\w*(?:\.\w+)*"
WRAPPERS = re.compile(r"^(?:(?:std::)?(?:filesystem::|fs::)?(?:path|absolute|weakly_canonical|canonical|string|string_view|move)"
                      r"|(?:echo::)?path_from_utf8|(?:echo::test::|test::)?extended_length)\s*[({]")
ASSIGNMENT = re.compile(rf"({NAME})\s*(?:\[(?:[^\[\]]|\[[^\[\]]*\])*\]\s*)?=(?!=)")
CONSTRUCTED = re.compile(r"\bpath\s+(\w+)\s*[({]")
ARGUMENT_LIST = re.compile(r"(\w+)\s*[({]\s*argv\s*[+\[]")
CALL = re.compile(r"\b(\w+)\s*\(")
BODY = re.compile(r"\s*(?:const\s*)?(?:noexcept\s*)?(?:->[^{;]*)?\{")
DECLARED = re.compile(r"(?:\b(?!return\b|else\b)\w+|[>&*])\s+[&*]*(\w+)\s*(?=[=({;,])|,\s*(\w+)\s*=")
COMMENT_OR_TEXT =re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.S)
FROM_OUTSIDE = "argv"
KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "catch"}


def without_comments(text):
    def blank(match):
        found = match[0]
        if found == '"ECHO_TEST_TMP"':
            return FROM_OUTSIDE
        return '""' if found[0] == '"' else "\n" * found.count("\n")
    return re.sub(r"\bargv\s*\[\s*0\s*\]", "this_program", COMMENT_OR_TEXT.sub(blank, text))


def arguments(text, start):
    """The arguments of the call whose '(' is just before `start`, and where the call ends."""
    depth, first, found = 1, start, []
    for at in range(start, len(text)):
        ch = text[at]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                return found + [text[first:at]], at + 1
        elif ch == "," and depth == 1:
            found.append(text[first:at])
            first = at + 1
    return found + [text[first:]], len(text)


def first_folder(expression):
    """The variable a path expression starts with; what follows a '/' is a name below it."""
    expression = expression.strip()
    while wrapper := WRAPPERS.match(expression):
        expression = expression[wrapper.end():].strip()
    if re.match(r"[\w:]+\s*\([^)]*\b" + FROM_OUTSIDE + r"\b", expression):   # a helper that reads one flag or variable
        return FROM_OUTSIDE
    name = re.match(NAME, expression)
    return name[0] if name and not expression[name.end():].lstrip().startswith(("(", "::")) else None


class Source:
    def __init__(self, text):
        self.code = without_comments(text)
        self.locals = {}   # function start -> the names it declares
        self.calls, self.functions = [], []   # (name, arguments, position), (name, parameters, start, end)
        for match in CALL.finditer(self.code):
            if match[1] in KEYWORDS:
                continue
            passed, end = arguments(self.code, match.end())
            body = BODY.match(self.code, end)
            if body and all(not p.strip() or re.search(r"\s", p.strip()) for p in passed):
                names = [re.findall(r"\w+", p.split("=")[0]) for p in passed]
                self.functions.append((match[1], [n[-1] if n else None for n in names], match.start(), arguments(self.code, body.end())[1]))
            else:
                self.calls.append((match[1], passed, match.start()))

    def variable(self, name, at):
        """`name` as seen from position `at`: a local belongs to its function, anything else to the file."""
        if name is None or name == FROM_OUTSIDE:
            return name
        for function in self.functions:
            if function[2] <= at < function[3] and self.is_local(name.split(".")[0], function):
                return function[2], name
        return name

    def is_local(self, name, function):
        _, parameters, start, end = function
        if start not in self.locals:
            self.locals[start] = {n for pair in DECLARED.findall(self.code, start, end) for n in pair} | set(parameters)
        return name in self.locals[start]

    def unclaimed(self):
        code, flows = self.code, []   # (from, to)
        for match in ARGUMENT_LIST.finditer(code):
            flows.append((FROM_OUTSIDE, self.variable(match[1], match.start())))
        for match in [*ASSIGNMENT.finditer(code), *CONSTRUCTED.finditer(code)]:
            value = arguments(code[match.end():code.find(";", match.end())], 0)[0][0]
            for part in re.split(r"(?<!:)[?:](?!:)", value):
                flows.append((self.variable(first_folder(part), match.start()), self.variable(match[1], match.start())))
        claimed, deletes = set(), []
        for name, passed, at in self.calls:
            given = [self.variable(first_folder(p), at) for p in passed]
            if name == "claim_scratch":
                claimed.add(given[0])
            elif name in ("remove_all", "remove_tree"):
                deletes.append((given[0], code.count("\n", 0, at) + 1))
            for function, parameters, start, _ in self.functions:
                if function == name:
                    flows += [(source, (start, parameter)) for source, parameter in zip(given, parameters) if parameter]
        outside, size = {FROM_OUTSIDE}, 0
        while size != len(outside):
            size = len(outside)
            outside |= {target for source, target in flows if source in outside and target not in claimed}
        return [line for name, line in deletes if name in outside]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    root = parser.parse_args().root
    files = [f for folder in ("tests", "tools") for kind in ("*.cpp", "*.hpp") for f in sorted((root / folder).rglob(kind))]
    if not files:
        sys.exit(f"FAIL no sources under {root}")
    found = []
    for file in files:
        text = file.read_text(encoding="utf-8", errors="replace")
        if "remove_all" in text or "remove_tree" in text:
            found += [f"{file.relative_to(root).as_posix()}:{line}" for line in Source(text).unclaimed()]
    for place in found:
        print(f"FAIL {place}: empties a folder that came from an argument; call claim_scratch (tests/scratch_guard.hpp) on it first")
    print(f"{'FAIL' if found else 'PASS'} check_scratch_claims: {len(files)} files, {len(found)} unclaimed")
    sys.exit(1 if found else 0)


if __name__ == "__main__":
    main()
