"""Writes THIRD_PARTY_NOTICES.txt from the licence files vendored under third_party/.

    python tools/third_party_notices.py            rewrite THIRD_PARTY_NOTICES.txt
    python tools/third_party_notices.py --check    exit 1 when the file is missing or out of date

Every folder under third_party/ that holds a licence file is bundled in the release (code linked into
the executables, or fonts copied beside them), so each one's licence (and an Apache NOTICE) goes in verbatim.
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
THIRD_PARTY = ROOT / "third_party"
OUT = ROOT / "THIRD_PARTY_NOTICES.txt"

# third_party/<folder> -> the pins.tsv rows it vendors (fonts holds two).
PIN_NAMES = {"fonts": ["inter", "jetbrains-mono"]}
LICENCE_PREFIXES = ("LICENSE", "LICENCE", "COPYING", "NOTICE")   # NOTICE: Apache-2.0 4(d)


def licence_files(folder):
    return sorted(p for p in folder.iterdir()
                  if p.is_file() and (p.name.upper().startswith(LICENCE_PREFIXES) or p.name.upper().endswith("-OFL.TXT")))


def read_pins():
    pins = {}
    for line in (THIRD_PARTY / "pins.tsv").read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) >= 3:
            pins[fields[0]] = (fields[1], fields[2])
    return pins


def read_text(path):
    text = path.read_bytes().decode("utf-8-sig", errors="replace").replace("\r\n", "\n")
    return text.rstrip() + "\n"


def render():
    pins = read_pins()
    rule = "=" * 78
    parts = [
        "EchoConstruct - third-party notices\n",
        "\n",
        "EchoConstruct includes the third-party software listed below. Each component is\n",
        "used under its own licence, reproduced in full in this file and in the licenses\\\n",
        "folder of the release. EchoConstruct's own licence is in LICENSE; NOTICE says\n",
        "what EchoConstruct does not claim (Echo VR, its assets and its formats).\n",
        "\n",
        "The Microsoft Visual C++ runtime DLLs beside the executable (vcruntime140*.dll,\n",
        "msvcp140*.dll and concrt140.dll) are Microsoft's redistributable files, shipped\n",
        "unmodified under the distributable-code terms of the Visual Studio licence.\n",
        "\n",
        "EVR-Runtime by heisthecat31 and contributors (https://github.com/echo-vrce/EVR-Runtime)\n",
        "is not bundled: the editor downloads its signed releases from that address, on\n",
        "your consent. Its licence, the Apache License 2.0 with the EVR-Runtime Credit\n",
        "Condition, is printed below, and the editor puts it beside the files it installs.\n",
        "\n",
        "nevr-runtime itself (https://github.com/EchoTools/nevr-runtime) is not bundled\n",
        "either. EchoConstruct includes its plugin SDK header (nevr-sdk below), and its\n",
        "Wwise sound bank writer and WAV reader are adapted, with changes, from nevr-runtime's\n",
        "tools/internal/wwisebank. Both are under the Apache License 2.0 printed below.\n",
        "\n",
        "ispc is the compiler that builds bc7e. It is not in the release, but parts of its\n",
        "standard library are compiled into EchoConstruct, so its licence is printed too.\n",
        "\n",
        "Echo-RS (https://github.com/echo-vrce/Echo-RS) is not bundled. The server file of a\n",
        "map starts from the network ids, start values and events in its src/engine/data,\n",
        "converted into a table in EchoConstruct. Echo-RS is under the MIT licence; some of\n",
        "those files come from nevr-server-rs, Copyright 2026 EchoTools, under the Apache\n",
        "License 2.0. Both licences and Echo-RS's NOTICE are printed below.\n",
        "\n",
        "echo_symbols.tsv (data/echo_symbols.tsv in the source) holds names from\n",
        "echo-symbols (github.com/Dualgame/echo-symbols), data CC0 1.0, converted by\n",
        "tools/import_echo_symbols.py. Its data is dedicated to the public domain; the\n",
        "credit is given with thanks, not as a licence condition.\n",
    ]
    folders = sorted(p for p in THIRD_PARTY.iterdir() if p.is_dir())
    for folder in folders:
        files = licence_files(folder)
        if not files:
            continue
        names = PIN_NAMES.get(folder.name, [folder.name])
        parts += ["\n", rule + "\n"]
        for name in names:
            url, ref = pins.get(name, ("", ""))
            if not url:
                raise SystemExit(f"third_party/{folder.name}: no pins.tsv row named '{name}'")
            parts.append(f"{name} {ref}  {url}\n")
        parts.append(rule + "\n")
        for licence in files:
            parts += ["\n", f"--- third_party/{folder.name}/{licence.name} ---\n", "\n", read_text(licence)]
    return "".join(parts)


def main():
    text = render()
    if "--check" in sys.argv[1:]:
        current = OUT.read_text(encoding="utf-8") if OUT.exists() else ""
        if current.replace("\r\n", "\n") != text:
            print("THIRD_PARTY_NOTICES.txt is out of date: run python tools/third_party_notices.py")
            return 1
        print("THIRD_PARTY_NOTICES.txt is current")
        return 0
    OUT.write_text(text, encoding="utf-8", newline="\n")
    print(f"wrote {OUT.name} ({len(text)} chars)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
