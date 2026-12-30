"""The only writer of tests/data/quest_export/pc_golden.tsv (QUEST_EXPORT_DESIGN §10.1 V8).

  python -I tools/pc_golden.py --build <build dir> --write --commit <sha>
      runs `quest_seams_tests pc-golden --print` twice from a build of the pre-train commit <sha>, refuses when the
      two runs differ, and writes the golden for review in its own commit.
  python -I tools/pc_golden.py --build <build dir>
      runs the read-only check (`quest_seams_tests pc-golden`), the same as the quest_pc_golden test row.
"""
import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
GOLDEN = ROOT / "tests" / "data" / "quest_export" / "pc_golden.tsv"


def run(exe, *args):
    proc = subprocess.run([str(exe), "pc-golden", *args], capture_output=True, text=True)
    return proc.returncode, proc.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", required=True, type=pathlib.Path)
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--commit", help="the source commit the build was made from (required with --write)")
    args = parser.parse_args()
    exe = args.build / "quest_seams_tests.exe"
    if not exe.is_file():
        sys.exit(f"FAIL pc_golden: {exe} is not built")
    if not args.write:
        code, out = run(exe)
        print(out, end="")
        return code
    if not args.commit:
        sys.exit("FAIL pc_golden: --write needs --commit <the pre-train commit the build came from>")
    first, second = run(exe, "--print"), run(exe, "--print")
    if first[0] != 0 or first != second:
        sys.exit("FAIL pc_golden: the fixture maps did not build the same bytes twice:\n" + first[1] + second[1])
    rows = [line for line in first[1].splitlines() if line.count("\t") == 2]
    if not rows:
        sys.exit("FAIL pc_golden: quest_seams_tests printed no fixture rows")
    GOLDEN.parent.mkdir(parents=True, exist_ok=True)
    text = (f"# Written by tools/pc_golden.py --write from a build of {args.commit}. Never edit by hand.\n"
            "fixture\tsha256\tbytes\n" + "\n".join(rows) + "\n")
    GOLDEN.write_bytes(text.encode("utf-8"))
    print(f"wrote {GOLDEN} ({len(rows)} fixtures)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
