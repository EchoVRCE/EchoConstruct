"""Takes out of a staged release what only the people who write EchoConstruct need, and checks that it is out.

    python tools/package/release_clean.py <staged folder>           cleans the folder in place
    python tools/package/release_clean.py --check <staged folder>   FAIL lines and exit 1 when something is left

The tables in the source tree say where each value comes from: places in the game's program, our reports, tests and
work packages. No program reads that, so the release goes without it. A table that gains such a column gets a line in
SOURCE_COLUMNS; --check fails until it has one.
"""
import argparse
import re
import sys
from pathlib import Path

# Lines that start with '#' and are read: the lighting fits' header, the helper ledger's seal, and the first line of a
# generated map template, by which check_package.ps1 knows a file that must never ship.
READ_LINE = re.compile(rb"#[a-z0-9_]+\t|# seal |# EditorMk2 map template")

# table -> columns that only name a source. Each cell becomes "-": readers want the column, and some want it filled.
SOURCE_COLUMNS = {
    "SCRIPT_TYPE_CATALOG.tsv": ["registrar", "marker_va"],
    "DLL_BIND_TYPES.tsv": ["bind_rva"],
    "DLL_BIND_PORTS.tsv": ["bind_rva"],
    "bake_level_verdicts.tsv": ["volumes_evidence", "reflections_evidence"],
    "combat_submodes.tsv": ["evidence"],
    "component_editability.tsv": ["packet", "source", "reason"],
    "enum_names.tsv": ["source"],
    "f9_families.tsv": ["why"],
    "flash_proof.tsv": [5],   # its column names stand in a comment
    "frames.tsv": ["evidence"],
    "identities.tsv": ["source"],
    "level_session_roles.tsv": ["evidence"],
}

# What the script tools of the source tree wrote for each other; no shipped program opens them.
TOOL_TABLES = ["EXECUTION_BINDINGS", "EXECUTION_GRAPH", "EXECUTION_THREAD", "EXECUTION_THREAD_DATA", "EXPRESSION_GET_BY_CLASS",
               "EXPRESSION_GET_HASHES", "MINIMAL_LIBRARY", "RUNTIME_FUNCTIONS", "SCRIPT_TYPE_PORTS", "SLOT_FUNCTIONS"]

# Checks that are still to be made in the game have ids that several tables share.
REWORDED = [(re.compile(rb"\bIG-FW-(\d+)"), rb"check-\1"), (re.compile(rb" at rva [0-9a-fx]+"), b"")]

ANYWHERE = {
    "a place in the game's program": rb"(?i)\b(?:sub|loc|unk|off|[qd]?word|byte|nullsub)_1[0-9a-f]{8}\b|(?<![0-9a-f])0x14[01][0-9a-f]{6}(?![0-9a-f])",
    "a note about the game's machine code": rb"(?i)\bdecompil|\bdisassembl|\bhex-?rays|\bghidra|\bpseudocode|\bida (?:echovr|database|export|enum)|(?-i:\bIDA\b)",
    "our own reports or work packages": rb"(?<![A-Za-z])orch[/\\][A-Za-z]|\b(?:FW|FWR|GF|IG|PKT|QSH|GLR)-[A-Z0-9]{2,}|\bW\d-[A-Z]{3,}",
    "an agent's name": rb"\beng-[a-z]+\d*\b(?!\.)|\bintegrator\d*\b",
    "a commit": rb"\bcommit [0-9a-f]{7,40}\b",
}
IN_TABLES = {
    "our own documents": rb"\b[A-Z][A-Z0-9_]{4,}\.md\b|(?<![A-Za-z])recon[/\\]",
    "a place in the game's program": rb"(?i)\brva (?:0x)?[0-9a-f]{4,}",
}


def is_text(data):
    return b"\0" not in data[:8192]


def files_of(folder):
    return [p for p in sorted(folder.rglob("*")) if p.is_file()]


def clean_table(name, data):
    columns = SOURCE_COLUMNS.get(name)
    if columns is not None and isinstance(columns[0], int):
        at = columns
        columns = None
    else:
        at = []
    out = []
    for line in data.splitlines(keepends=True):
        if line.startswith(b"#") and not READ_LINE.match(line):
            continue
        body = line.rstrip(b"\r\n")
        cells = body.split(b"\t")
        if columns:
            names = [c.decode("utf-8") for c in cells]
            missing = [c for c in columns if c not in names]
            if missing:
                raise SystemExit(f"{name} has no column {', '.join(missing)}; correct SOURCE_COLUMNS")
            at, columns = [names.index(c) for c in columns], None
        elif at and body:
            for i in at:
                if i < len(cells) and cells[i]:
                    cells[i] = b"-"
            line = b"\t".join(cells) + line[len(body):]
        for pattern, text in REWORDED:
            line = pattern.sub(text, line)
        out.append(line)
    return b"".join(out)


def clean(folder):
    for name in TOOL_TABLES:
        (folder / "script" / "catalog" / f"{name}.tsv").unlink(missing_ok=True)
    changed = 0
    for path in files_of(folder):
        if path.suffix != ".tsv":
            continue
        data = path.read_bytes()
        cleaned = clean_table(path.name, data)
        if cleaned != data:
            path.write_bytes(cleaned)
            changed += 1
    print(f"release_clean: {changed} tables without their notes")


def check(folder):
    failures = []
    for path in files_of(folder):
        rel = path.relative_to(folder).as_posix()
        # Other people's licences, and the file list with its hashes.
        if rel.startswith("licenses/") or rel in ("MANIFEST.txt", "THIRD_PARTY_NOTICES.txt"):
            continue
        data = path.read_bytes()
        table = path.suffix == ".tsv"
        if not is_text(data):
            if path.suffix not in (".exe", ".dll"):
                continue
            data = b"\n".join(re.findall(rb"[\t\r\n\x20-\x7e]{6,}", data) + [m.replace(b"\0", b"") for m in re.findall(rb"(?:[\x20-\x7e]\0){6,}", data)])
        rules = list(ANYWHERE.items()) + (list(IN_TABLES.items()) if table else [])
        for what, pattern in rules:
            hits = list(re.finditer(pattern, data))
            if hits:
                shown = data[max(0, hits[0].start() - 20):hits[0].end() + 20].decode("utf-8", "replace")
                failures.append(f"FAIL internal: {rel} names {what} ({len(hits)}x): '{' '.join(shown.split())}'")
        if table:
            notes = [line for line in data.splitlines() if line.startswith(b"#") and not READ_LINE.match(line)]
            if notes:
                failures.append(f"FAIL internal: {rel} holds {len(notes)} comment lines: '{notes[0][:60].decode('utf-8', 'replace')}'")
    for name in TOOL_TABLES:
        if (folder / "script" / "catalog" / f"{name}.tsv").exists():
            failures.append(f"FAIL internal: script/catalog/{name}.tsv is a table of our tools, and no program reads it")
    print("\n".join(failures) if failures else "release_clean: PASS")
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("folder", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    if not args.folder.is_dir():
        parser.error(f"{args.folder} is not a folder")
    if args.check:
        return check(args.folder)
    clean(args.folder)
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
