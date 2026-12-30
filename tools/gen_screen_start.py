"""Writes data/ui/screen_start.tsv: what each stock script does to its own screen while the level starts, before a match.

    python -I tools/gen_screen_start.py <corpus dir> <lift_dump.exe> <cache dir>

Every script on an actor with a CCanvasUICR or CR15UIPage2CR component is lifted (lift_dump --graph, cached) and its
OnInitialize and OnStart chains are followed the way the game runs them on a level nobody has started a match in:
network variables hold nothing (0, false, no symbol, so a Switch takes its default exit), and a variable of the script
holds what its row in the level gives it. A chain stops at the first value this cannot know, so a row in the table is
never a guess. The player is assumed to be alone, with nothing wrong, the pointer lesson and a first match behind them,
on a server with its default settings (KNOWN_PROFILE, QUIET).

"open" says the script opens its own page (CR15UIPageCR), which runs its delegate_OnPageEnabled chain. What that does to the
screens the page holds elements of has the component "page". A "go" row says the script opens another page instead: the
variable that names its actor.

data/ui/screen_writes.tsv gets every text and picture that a step of these scripts writes at any time.
"""
import collections
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "recon", "opaque", "script"))
sys.path.insert(0, os.path.join(ROOT, "recon", "rung6_layouts"))
import script_cr_codec  # noqa: E402
from radhash import rad_hash  # noqa: E402

SELF = 0xC8C33E48297612B6
UNSET = 0xFFFFFFFFFFFFFFFF
KNOWN_PROFILE = {"npe|pointer|version": 1, "npe|firstmatch|completed": True}
# Expressions that say something is going on: a search for a match, a penalty for quitting, a headset of its own.
QUIET = {"R15NetEarlyQuitPenaltyExpression", "R15NetEarlyQuitFeatureFlagExpression", "R15NetMatchmakingStatusExpression", "R15HeadsetTypeExpression"}
SETTINGS = {"R15NetClientSettingsFlag", "R15NetClientSettingsInt", "R15NetClientSettingsReal"}
NET_DEFAULT = {"R15NetInt": 0, "R15NetReal": 0.0, "R15NetFlag": False, "R15NetSymbol": UNSET}
WAITS = ("Wait", "Delay")
STEPS = 400
ENABLE_NODES = {"R15UIPage2EnablePageNode": "page", "R15UIEnablePageNode": "open"}
# Steps that write a text or a picture: what they write, and their inputs for the actor and the element.
WRITERS = {
    "SetText2Node": ("text", "actorname", "uiitemname"), "AppendTextNode": ("text", "actorname", "uiitemname"),
    "SetLocalizedTextNode": ("text", "actorname", "uiitemname"), "R15NetSetServiceStatusTextUINode": ("text", "actorname", "uiitemname"),
    "R15NetSetSocialGroupTextNode": ("text", "actor", "uielementname"), "R15TextEntrySetTextNode": ("text", "actor", "element"),
    "SetSpriteUINode": ("picture", "actorname", "itemname"), "R15DynLoadTextureBehaviorNode": ("picture", "actor", "elementname"),
}
BOUND = {0: "text", 6: "picture"}   # a binding's type: a string or a symbol variable
PAGE_OPENED = rad_hash("delegate_OnPageEnabled")
ENABLE_PAGE = rad_hash("enablepage")


class Unknown(Exception):
    pass


class OtherPage(Exception):
    """The script opens another page and closes its own."""


class Ref:
    """A value the script's row in the level holds: the id of its variable."""

    def __init__(self, var_id):
        self.id = var_id


def file_hash(name):
    stem = name.rsplit(".", 1)[0]
    return int(stem, 16) if stem.lower().startswith("0x") else rad_hash(stem)


class Graph:
    def __init__(self, text):
        self.type, self.lits, self.links, self.reads, self.data = {}, collections.defaultdict(dict), collections.defaultdict(dict), {}, {}
        self.vars, self.nvar, self.funcs, self.start = {}, {}, {}, {}
        for line in text.splitlines():
            t = line.split("\t")
            if t[0] == "node": self.type[t[1]] = t[2]
            elif t[0] == "lit": self.lits[t[1]][t[2]] = self.literal(t)
            elif t[0] == "link": self.links[t[1]].setdefault(t[2], t[3])
            elif t[0] == "read": self.reads[t[2], t[3]] = t[1]
            elif t[0] == "data": self.data[t[3], t[4]] = (t[1], t[2])
            elif t[0] == "var":
                self.vars[t[1]] = (int(t[3], 16), int(t[5], 16) if len(t) > 5 and t[5] else None)
                if t[2] == "flag": self.start[t[1]] = t[4] == "1"
                elif t[2] == "int" and t[4] == "-": self.start[t[1]] = 0
            elif t[0] == "nvar": self.nvar[t[1]] = t[2]
            elif t[0] == "func": self.funcs[t[1]] = t[2]

    @staticmethod
    def literal(t):
        kind, value = t[3], t[4]
        if kind == "6":
            text = t[5] if len(t) > 5 else ""
            return "" if text in ("\\e", "\\0") else text
        if kind == "1": return struct.unpack("<f", struct.pack("<I", int(value, 16)))[0]
        if kind == "4": return value != "0"
        if kind == "0": return int(value, 16) if re.search("[a-f]", value) else int(value)
        return int(value, 16)


class Run:
    def __init__(self, graph, page=False):
        self.g, self.set, self.out, self.bindings, self.steps, self.page = graph, {}, [], [], 0, page

    def get(self, node, port, default=None):
        g = self.g
        if (node, port) in g.reads: return self.variable(g.reads[node, port])
        if (node, port) in g.data: return self.expression(*g.data[node, port])
        if port in g.lits[node]: return g.lits[node][port]
        if default is None: raise Unknown
        return default

    def variable(self, name):
        if name in self.set:
            if self.set[name] is Unknown: raise Unknown
            return self.set[name]
        if name not in self.g.vars: raise Unknown
        key, var_id = self.g.vars[name]
        if key == SELF: return SELF
        if self.page and name in self.g.start: return self.g.start[name]
        if var_id is None: raise Unknown
        return Ref(var_id)

    def known(self, node, port, default=None):
        value = self.get(node, port, default)
        if isinstance(value, Ref): raise Unknown
        return value

    def expression(self, node, port):
        kind = self.g.type.get(node, "")
        if kind in NET_DEFAULT: return NET_DEFAULT[kind]
        if kind == "R15NetClientProfileIntExpression" and self.known(node, "key") in KNOWN_PROFILE: return KNOWN_PROFILE[self.known(node, "key")]
        if kind == "inttostring": return str(int(self.known(node, "value_in"))).zfill(int(self.known(node, "numleadingzeros", 0)))
        if kind == "PrintSymbolExpression": return self.known(node, "input")
        if kind == "Not": return not self.known(node, "value")
        if kind == "BoolToInteger": return int(bool(self.known(node, "value")))
        if kind in ("EqualInteger", "EqualSymbol"): return self.known(node, "a") == self.known(node, "b")
        if self.page:
            if kind in QUIET: return False
            if kind in ("R15NetPartyPermissionsExpression", "R15NetCombatPurchaseExpression"): return True
            if kind == "PrintFlagExpression": return self.known(node, "input")
            if kind in SETTINGS: return self.known(node, "defval")
            if kind == "R15NetPartyExpression" and port in ("count", "ishost"): return 1
            if kind == "R15NetClientProfileFlagExpression": return KNOWN_PROFILE.get(self.known(node, "key"), self.known(node, "defval"))
            if kind == "R15UIPageEnabledExpression" and self.own(node, "actor"): return True
            if kind == "NotEqualInteger": return int(self.known(node, "a")) != int(self.known(node, "b"))
            if kind == "LessOrEqualInteger": return self.known(node, "a") <= self.known(node, "b")
            if kind == "GreaterInteger": return self.known(node, "a") > self.known(node, "b")
            if kind in ("SelectInteger", "SelectSymbol", "SelectText"): return self.known(node, "if true" if self.known(node, "condition") else "if false")
        if kind == "SelectBool": return self.known(node, "if true" if self.known(node, "condition") else "if false")
        raise Unknown

    def own(self, node, port):
        try: return self.known(node, port, UNSET) in (SELF, UNSET)
        except Unknown: return False

    # Whose screen a step changes: the script's own, or one its page holds elements of. None: neither.
    def target(self, node, port, component_port):
        if self.own(node, port): return self.get(node, component_port, UNSET)
        return "page" if self.page else None

    def emit(self, node, item_port, component, what, value):
        try:
            item = 0 if item_port is None else self.get(node, item_port)
            self.out.append((component, item, what, value()))
        except Unknown:
            pass

    def act(self, node, kind):
        g = self.g
        if kind == "SetVariable":
            try: self.set[g.nvar.get(node)] = self.get(node, "value")
            except Unknown: self.set[g.nvar.get(node)] = Unknown
        elif kind == "SetText2Node" and (screen := self.target(node, "actorname", "componentname")) is not None:
            self.emit(node, "uiitemname", screen, "text", lambda: self.known(node, "text") if screen == "page" else self.get(node, "text"))
        elif kind == "ShowUINode" and (screen := self.target(node, "actorname", "componentname")) is not None:
            self.emit(node, "itemname", screen, "show", lambda: int(self.known(node, "show")))
        elif kind == "SetAlphaUINode" and self.own(node, "actorname"):
            self.emit(node, "itemname", self.get(node, "componentname", UNSET), "alpha", lambda: float(self.known(node, "alpha")))
        elif kind == "SetColorUINode" and self.own(node, "actorname"):
            self.emit(node, "itemname", self.get(node, "componentname", UNSET), "colour", lambda: tuple(float(self.known(node, "color." + a, 0.0)) for a in "xyz"))
        elif kind == "EnableCanvasNode" and self.own(node, "actor"):
            self.emit(node, None, self.get(node, "component", UNSET), "screen", lambda: int(self.known(node, "enable")))
        elif kind in ENABLE_NODES and (node, "actor") in g.reads and self.own(node, "actor"):
            self.out.append((UNSET, 0, ENABLE_NODES[kind], 1))
        elif kind == "CreateUIBindingsNode" and self.own(node, "actor"):
            for i in range(int(g.lits[node].get("bindings.used", 0))):
                item, var = g.lits[node].get(f"bindings.{i}.uiitemname"), g.lits[node].get(f"bindings.{i}.variablename")
                if not g.lits[node].get(f"bindings.{i}.type", 0) and item is not None: self.bindings.append((node, item, var))

    def follow(self, node):
        while node is not None and self.steps < STEPS:
            self.steps += 1
            kind = self.g.type.get(node, "")
            links = self.g.links.get(node, {})
            if kind == "Branch":
                try: taken = bool(self.known(node, "condition")) != bool(self.g.lits[node].get("negate", False))
                except Unknown: return
                node = links.get("0" if taken else "1")
                continue
            if kind == "Switch":
                try: value = self.known(node, "value")
                except Unknown: return
                if value != UNSET: return
                node = links.get("0")
                continue
            if kind == "R15NetIsDedicatedNode":   # a player's game, not a server
                node = links.get("1")
                continue
            if self.page and kind == "WaitUntil":
                node = links.get("0")
                continue
            if kind.startswith(WAITS) and kind != "WaitAFrameNode": return
            if kind == "CallFunction":
                entry = self.g.funcs.get(self.g.nvar.get(node))
                if self.page and self.opens_page(entry): self.go(node)
                self.follow(entry)
            self.act(node, kind)
            node = links.get("0")

    # A function that waits for the closing animation and then calls EnablePage on another page's script.
    def opens_page(self, node):
        seen = set()
        while node is not None and node not in seen:
            seen.add(node)
            if self.g.type.get(node) == "CallExternalFunction" and self.g.lits[node].get("function") == ENABLE_PAGE: return True
            node = self.g.links.get(node, {}).get("0")
        return False

    def go(self, call):
        pages = [self.get(call, port) for (node, port) in self.g.reads if node == call and port.startswith("actor_")]
        if len(pages) == 1 and isinstance(pages[0], Ref):
            self.out = [("page", 0, "go", pages[0])]
            raise OtherPage
        raise Unknown

    def finish(self):
        if self.page: starts = [n for n, kind in self.g.type.items() if kind == "OnEvent" and self.g.lits[n].get("event") == PAGE_OPENED and self.own(n, "actor")]
        else: starts = [n for first in ("OnInitialize", "OnStart") for n, kind in self.g.type.items() if kind == first]
        try:
            for node in starts: self.follow(node)
        except OtherPage:
            pass
        names = {key: name for name, (key, _) in self.g.vars.items()}
        for node, item, var in self.bindings:
            value = self.set.get(names.get(var))
            if isinstance(value, str): self.emit(node, None, self.get(node, "componentname", UNSET), "text", lambda v=value: v); self.out[-1] = (self.out[-1][0], item, "text", value)
        last = {}
        for component, item, what, value in self.out:
            key = (self.show(component), self.show(item), what)
            last.pop(key, None)
            last[key] = self.show(value) if isinstance(value, Ref) else value
        return last

    # Every (actor, component, element, what) a step names outright or by a variable of the script's row in the level,
    # and how many steps work theirs out while they run.
    def writes(self):
        targets = []
        for node, kind in self.g.type.items():
            lits = self.g.lits[node]
            if kind in WRITERS:
                what, actor, item = WRITERS[kind]
                targets.append((node, what, actor, item))
            elif kind == "BindUINode" and lits.get("type", 0) in BOUND:
                targets.append((node, BOUND[lits.get("type", 0)], "actorname", "uiitemname"))
            elif kind == "CreateUIBindingsNode":
                bound = [(i, BOUND.get(lits.get(f"bindings.{i}.type", 0))) for i in range(int(lits.get("bindings.used", 0)))]
                targets += [(node, what, "actor", f"bindings.{i}.uiitemname") for i, what in bound if what]
        found, missed = set(), 0
        for node, what, actor_port, item_port in targets:
            try: actor = self.get(node, actor_port, UNSET)
            except Unknown: actor = "page"
            try:
                found.add((self.show(SELF if actor == UNSET else actor), self.show(self.get(node, "componentname", UNSET)), self.show(self.get(node, item_port)), what))
            except Unknown:
                missed += 1
        return sorted(found), missed

    @staticmethod
    def show(v):
        if isinstance(v, Ref): return f"@{v.id:x}"
        return "*" if v == UNSET else f"{v:016x}" if isinstance(v, int) else v


def cell(what, value):
    if what == "colour": return " ".join(f"{c:.4f}" for c in value)
    return f"{value:g}" if isinstance(value, float) else str(value)


def row_actors(path):
    data = open(path, "rb").read()
    count = struct.unpack_from("<Q", data, 48)[0]
    stride = struct.unpack_from("<Q", data, 8)[0] // max(1, struct.unpack_from("<Q", data, 40)[0])
    return {struct.unpack_from("<Q", data, 56 + stride * i + 8)[0] for i in range(count)}


def main():
    corpus, lift_dump, cache = sys.argv[1:4]
    os.makedirs(cache, exist_ok=True)
    names = {}
    for line in open(os.path.join(ROOT, "data", "echo_symbols.tsv"), encoding="utf-8", errors="replace"):
        t = line.rstrip("\r\n").split("\t")
        if len(t) > 1 and t[0].startswith("0x"): names[int(t[0], 16)] = t[1]
    containers = {file_hash(f): f for f in os.listdir(os.path.join(corpus, "StreamingScriptWin10"))}
    scripts = set()
    for level in sorted(os.listdir(os.path.join(corpus, "CScriptCRWin10"))):
        actors = set()
        for kind in ("CCanvasUICRWin10", "CR15UIPage2CRWin10", "CR15UIPageCRWin10"):
            path = os.path.join(corpus, kind, level)
            if os.path.exists(path): actors |= row_actors(path)
        if not actors: continue
        model, _ = script_cr_codec.decode(open(os.path.join(corpus, "CScriptCRWin10", level), "rb").read())
        scripts |= {r["scriptasset"] for r in model.records if r["actornodeid"] in actors}
    rows, writes, unknown = [], [], 0
    for asset in sorted(scripts & containers.keys(), key=lambda a: names.get(a, f"{a:016x}")):
        cached = os.path.join(cache, f"{asset:016x}.graph")
        if not os.path.exists(cached):
            done = subprocess.run([lift_dump, "--graph", os.path.join(corpus, "StreamingScriptWin10", containers[asset]), ROOT], capture_output=True)
            open(cached, "wb").write(done.stdout)
        graph = Graph(open(cached, encoding="utf-8", errors="replace").read())
        for run in (Run(graph), Run(graph, page=True)):
            for (component, item, what), value in run.finish().items():
                rows.append((f"{asset:016x}", component, item, what, cell(what, value), names.get(asset, "")))
        found, missed = Run(graph).writes()
        writes += [(f"{asset:016x}", *row, names.get(asset, "")) for row in found]
        unknown += missed
    with open(os.path.join(ROOT, "data", "ui", "screen_start.tsv"), "w", encoding="utf-8", newline="\n") as out:
        out.write("# What a stock script does to its own actor's screen when a level starts, before a match. Written by tools/gen_screen_start.py.\n")
        out.write("# component * = any screen of the actor; page = the screens its page holds elements of, once the page opens\n")
        out.write("# @id = the value of that variable in the script's row in the level\n")
        out.write("script\tcomponent\telement\twhat\tvalue\tscript_name\n")
        for row in rows: out.write("\t".join(row) + "\n")
    with open(os.path.join(ROOT, "data", "ui", "screen_writes.tsv"), "w", encoding="utf-8", newline="\n") as out:
        out.write("# The texts and pictures of screens that a stock script writes at some time. Written by tools/gen_screen_start.py.\n")
        out.write(f"# actor {SELF:016x} = the script's own, page = the ones its page holds elements of; component * = any screen of the actor\n")
        out.write("# @id = the value of that variable in the script's row in the level\n")
        out.write("script\tactor\tcomponent\telement\twhat\tscript_name\n")
        for row in writes: out.write("\t".join(row) + "\n")
    print(len(writes), "writes,", unknown, "steps work out their target while they run")
    print(len(scripts), "scripts,", len(rows), "rows,", dict(collections.Counter(r[3] for r in rows)))


if __name__ == "__main__":
    main()
