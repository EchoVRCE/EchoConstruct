"""Checks the pages and licences of a release zip and compares its files with an earlier release.

    python tools/package/package_report.py <new.zip> [--previous <old.zip>] [--out <file list.txt>]
    python tools/package/package_report.py --strip-notes <staged folder>

Fails when a page links to a file or heading the zip lacks, when a guide page is not the one built into
EchoConstruct.exe (Help > Guide shows those), when no link leads to a guide page, or when a folder of
third_party has no licence in the zip. --strip-notes takes the writers' comments out of the staged pages; the
report lists the ones that still ask for something.
"""
import argparse
import posixpath
import re
import sys
import urllib.parse
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
THIRD_PARTY = REPO / "third_party"
# Nothing of these is in the zip: our own test hooks, and the loader earlier releases used.
NOT_SHIPPED = {"imgui_hooks", "echoloader"}
GUIDE = "docs/creator/"
LINK = re.compile(r"\]\(([^)\s]+)\)")


def read_zip(path):
    """Package-relative name -> (size, crc), without the one top folder; and the open archive."""
    archive = zipfile.ZipFile(path)
    files = {i.filename.split("/", 1)[1]: i for i in archive.infolist() if not i.is_dir() and "/" in i.filename}
    return archive, files


def without_comments(text):
    text = re.sub(r"^[ \t]*<!--.*?-->[ \t]*\n(?:[ \t]*\n)?", "", text, flags=re.S | re.M)   # a comment on lines of its own
    return re.sub(r"[ \t]*<!--.*?-->", "", text, flags=re.S)


def read_page(path):
    return path.read_bytes().decode("utf-8").replace("\r\n", "\n")


def strip_notes(folder):
    for page in [folder / "README.md", *sorted((folder / "docs").rglob("*.md"))]:
        page.write_text(without_comments(read_page(page)), encoding="utf-8", newline="\n")


def headings(text):
    """The anchors GitHub makes from a page's headings."""
    found = set()
    for title in re.findall(r"^#+ +(.+?) *$", text, re.M):
        found.add(re.sub(r"[^\w\- ]", "", title.lower()).replace(" ", "-"))
    return found


def check_pages(archive, files):
    pages = {name: archive.read(i).decode("utf-8").replace("\r\n", "\n") for name, i in files.items()
             if name.endswith(".md") and not name.startswith("licenses/")}
    problems, notes, linked = [], [], set()
    for name, text in pages.items():
        source = REPO / name
        for mark in re.findall(r"<!--\s*((?:CHECK|RELEASE):.*?)\s*-->", read_page(source) if source.is_file() else "", re.S):
            notes.append(f"{name}: {' '.join(mark.split())}")
        if "<!--" in text:
            problems.append(f"{name} still holds a writer's comment")
        for target in LINK.findall(text):
            if re.match(r"[a-z]+:", target):
                continue
            path, _, anchor = urllib.parse.unquote(target).partition("#")
            wanted = posixpath.normpath(posixpath.join(posixpath.dirname(name), path)) if path else name
            linked.add(wanted)
            if wanted not in files and not any(f.startswith(wanted + "/") for f in files):
                problems.append(f"dead link: {name} -> {target}")
            elif anchor and wanted in pages and anchor not in headings(pages[wanted]):
                problems.append(f"dead heading: {name} -> {target}")
    guide = [name for name in pages if name.startswith(GUIDE)]
    if not guide:
        problems.append(f"the zip has no guide page under {GUIDE}")
    program = archive.read(files["EchoConstruct.exe"])
    for name in guide:
        source = read_page(REPO / name) if (REPO / name).is_file() else ""
        if without_comments(source) != pages[name]:
            problems.append(f"{name} is not the page of this source tree")
        elif not any(form.encode("utf-8") in program for form in (source, source.replace("\n", "\r\n"))):
            problems.append(f"{name} has changed since EchoConstruct.exe was built: Help shows the old page")
        if name not in linked:
            problems.append(f"no page links to {name}")
    return problems, notes, len(pages), len(guide)


def check_licences(files):
    folders = sorted(p.name for p in THIRD_PARTY.iterdir() if p.is_dir() and p.name not in NOT_SHIPPED)
    return ([f"no licence text for third_party/{name}" for name in folders if not any(f.startswith(f"licenses/{name}/") for f in files)],
            len(folders))


def compare(old, new):
    lines = []
    for name in sorted(new.keys() - old.keys()):
        lines.append(f"added    {new[name].file_size:>12,}  {name}")
    for name in sorted(old.keys() - new.keys()):
        lines.append(f"gone     {old[name].file_size:>12,}  {name}")
    for name in sorted(old.keys() & new.keys()):
        if old[name].CRC != new[name].CRC:
            lines.append(f"changed  {new[name].file_size:>12,}  {name}  ({new[name].file_size - old[name].file_size:+,})")
    return lines


def total(files):
    return f"{len(files)} files, {sum(i.file_size for i in files.values()):,} bytes unpacked"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("zip", type=Path, nargs="?")
    parser.add_argument("--strip-notes", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if args.strip_notes:
        strip_notes(args.strip_notes)
        return 0
    if not args.zip:
        parser.error("give a zip")

    archive, files = read_zip(args.zip)
    page_problems, notes, pages, guide = check_pages(archive, files)
    licence_problems, licences = check_licences(files)
    report = [f"{args.zip.name}: {args.zip.stat().st_size:,} bytes, {total(files)}"]
    if args.previous:
        _, old = read_zip(args.previous)
        changes = compare(old, files)
        count = {kind: sum(line.startswith(kind) for line in changes) for kind in ("added", "gone", "changed")}
        report.append(f"{args.previous.name}: {args.previous.stat().st_size:,} bytes, {total(old)}")
        report.append(f"{count['added']} added, {count['gone']} gone, {count['changed']} changed")
    print("\n".join(report))
    if args.out:
        body = changes if args.previous else [f"{files[name].file_size:>12,}  {name}" for name in sorted(files)]
        args.out.write_text("\n".join(report + [""] + body) + "\n", encoding="utf-8")
        print(f"file list: {args.out}")
    for note in notes:
        print(f"still to confirm  {note}")
    problems = page_problems + licence_problems
    for problem in problems:
        print(f"FAIL  {problem}")
    if not problems:
        print(f"PASS  {pages} pages without a dead link, {guide} guide pages the same as in Help, {licences} licences")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
