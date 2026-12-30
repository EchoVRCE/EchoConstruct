"""Writes the Goal flash starter's three graphs (GOALFLASH-V3 §4.5, §4.7) into data/templates/graphs.

goal_flash.graph          core: goal events, server relays, both relay listeners, the lasers (set "models") and the tint
goal_flash_lights.graph   one light shard: the same listeners, flash_light, the room lights (set "lights")
goal_flash_objects.graph  one objects shard: the same listeners, flash_color, ticked models and props (sets "models", "props")

Every graph uses the same ids for what the starter's parameters set (listeners 9 and 11, Delays 14 and 16), so one
instantiate binds the same minted relay events and interval into each. The repeated block starts at the node both
listener chains join on (13) and ends at Delay 16; graph_starters.cpp repeats it `blinks` times.

  python tools/graph_templates/gen_goal_flash.py           write the three files
  python tools/graph_templates/gen_goal_flash.py --check   exit 1 if any graph repeats a node alias or differs on disk
"""
import struct
import sys
from pathlib import Path

OUT = Path(__file__).resolve().parents[2] / "data" / "templates" / "graphs"
NONE = "ffffffffffffffff"
BLUE = (0.008, 0.4710, 1.0, 1.0)      # the stock real4 team colours the v2 template carried
ORANGE = (1.0, 0.5180, 0.0040, 1.0)
BLUE_GOAL, ORANGE_GOAL = "233e476989bb1bdb", "83f24604303bc30a"   # nevt_increment_score_blue / _red


def fx(v):
    return struct.pack(">f", v).hex()


class Graph:
    def __init__(self, variables):
        self.lines = ["emk2-graph 1"] + [f"var\t{n}\treal4" for n in variables]
        self.aliases = {}
        self.links, self.tail = [], []

    def node(self, alias, nid, typ, x, y, lits=()):
        if alias in self.aliases:
            raise SystemExit(f"duplicate node alias {alias}")
        if nid in self.aliases.values():
            raise SystemExit(f"duplicate node id {nid} ({alias})")
        self.aliases[alias] = nid
        self.lines.append(f"node\t{nid}\t{typ}\t{x}\t{y}")
        for port, code, bits in lits:
            self.lines.append(f"lit\t{nid}\t{port}\t{code}\t{bits}\t\\0")
        return nid

    def chain(self, *ids):
        self.links += list(zip(ids, ids[1:]))

    def text(self):
        out = self.lines + [f"link\t{a}\t0\t{b}" for a, b in self.links] + self.tail
        return "\n".join(out) + "\n"


def listeners(g, setvars):
    """Listener -> Delay 0 -> each SetVariable, per team; returns the last node of each chain."""
    ends = []
    for team, (listener, delay, y, colour) in enumerate(((9, 25, 600, BLUE), (11, 26, 750, ORANGE))):
        g.node(f"relay_listener_{team}", listener, "OnEvent", 0, y, [("event", 2, "0000000000000000")])
        g.node(f"relay_delay0_{team}", delay, "DelayNode", 110, y + 60, [("time", 1, fx(0.0))])
        chain = [listener, delay]
        for k, (var, nid) in enumerate(setvars[team]):
            # the builder writes every SetVariable's colour from the team literal below; it is the data
            g.node(f"set_{var}_{team}", nid, "SetVariable", 220 + 110 * k, y,
                   [("value." + a, 1, fx(v)) for a, v in zip("xyzw", colour)])
            g.tail.append(f"nvar\t{nid}\t{var}")
            chain.append(nid)
        g.chain(*chain)
        ends.append(chain[-1])
    return ends


def reads(g, var, node, ports, lanes="xyz"):
    for p, a in zip(ports, lanes):
        g.tail.append(f"read\t{var}\t{node}\t{p}\t{a}")


def smpc(g, alias, nid, x, typ, path_port, type_code):
    return g.node(alias, nid, typ, x, 680, [(path_port, 2, NONE), ("materialname", 2, NONE), ("propertyname", 2, NONE),
                                           ("duration", 1, fx(0.0)), ("type", 0, str(type_code)), ("realval", 1, fx(0.0)),
                                           ("colorspace", 0, "1")])


def object_set(g, name, path, on, off):
    g.tail.append(f"tset\t{name}\t1\t{path}\t-\t-")
    g.tail += [f"tunit\t{name}\t{on}", f"tunit\t{name}\t{off}"]
    for n in (on, off):
        g.tail += [f"tbind\t{name}\t{n}\tactor\t4", f"tbind\t{name}\t{n}\tmaterialname\t5", f"tbind\t{name}\t{n}\tpropertyname\t6"]
    g.tail += [f"tbind\t{name}\t{off}\tval.{a}\t{7 + k}" for k, a in enumerate("xyzw")]


def delays(g, on_x, off_x):
    g.node("blink_on_wait", 14, "DelayNode", on_x, 680, [("time", 1, fx(0.25))])
    g.node("blink_off_wait", 16, "DelayNode", off_x, 680, [("time", 1, fx(0.25))])


def core():
    g = Graph(["flash_color", "flash_tint"])
    for team, (base, peer, event, y) in enumerate(((1, 27, BLUE_GOAL, 0), (5, 28, ORANGE_GOAL, 300))):
        g.node(f"goal_{team}", base, "OnEvent", 0, y, [("event", 2, event)])
        g.node(f"isserver_branch_{team}", base + 1, "Branch", 220, y)
        g.node(f"game_{team}", base + 2, "R15NetGameExpression", 100, y + 150)
        g.node(f"relay_send_{team}", base + 3, "R15NetSendEventNode", 440, y,
               [("excludepeer", 2, NONE), ("name", 2, "0000000000000000"), ("relay", 4, "0"), ("teamid", 0, "ffffffff")])
        g.node(f"peer_{team}", peer, "R15NetPeerExpression", 320, y + 150)
        g.chain(base, base + 1, base + 3)
        g.tail += [f"data\t{base + 2}\tisserver\t{base + 1}\tcondition", f"data\t{peer}\tselfandallpeers\t{base + 3}\tpeer"]
    ends = listeners(g, [[("flash_color", 10), ("flash_tint", 30)], [("flash_color", 12), ("flash_tint", 31)]])
    smpc(g, "lasers_on", 13, 440, "SetMaterialPropertyColorNode", "model", 1)
    g.node("tint_on", 40, "SetFullScreenTintNode", 660, 680, [("saturation", 1, fx(1.0)), ("restore", 4, "0")])
    smpc(g, "lasers_off", 15, 1100, "SetMaterialPropertyColorNode", "model", 1)
    # OFF is stock's end of a tint (7ac744786d0c7cf9 after its Delay): the level's own grade, not white. A level with
    # its own screen grade keeps a cast after (1, 1, 1) (GF-DIAG).
    g.node("tint_off", 41, "SetFullScreenTintNode", 1320, 680, [("saturation", 1, fx(1.0)), ("restore", 4, "0")])
    g.node("level_tint", 42, "GetMostRecentlySetLevelFSFXExpression", 1100, 820)
    g.tail += [f"data\t42\ttint.{c}\t41\ttint{p}" for c, p in zip("xyz", "rgb")]
    g.tail.append("order\t41\ttintr\ttintg\ttintb")
    delays(g, 880, 1540)
    for e in ends:
        g.chain(e, 13)
    g.chain(13, 40, 14, 15, 41, 16)
    reads(g, "flash_color", 13, [f"val.{a}" for a in "xyzw"], "xyzw")
    reads(g, "flash_tint", 40, ["tintr", "tintg", "tintb"])
    object_set(g, "models", 1, 13, 15)
    g.tail.append("comment\t24\t-20\t-120\t1500\t90\tGoal flash core: on the server, a goal relays a network event to every "
                  "headset; each headset sets the team colour and blinks the goal lasers (and the screen tint when on). "
                  "The room lights and the ticked objects blink in their own graphs, which hear the same relay events.")
    return g


def lights():
    g = Graph(["flash_light"])
    ends = listeners(g, [[("flash_light", 10)], [("flash_light", 12)]])
    g.node("light_on", 13, "SetLevelLightColorNode", 440, 680, [("level", 2, NONE), ("light", 2, "0000000000000000"), ("hex", 4, "0")])
    g.node("light_off", 15, "SetLevelLightColorNode", 880, 680, [("level", 2, NONE), ("light", 2, "0000000000000000"), ("hex", 4, "0")])
    delays(g, 660, 1100)
    for e in ends:
        g.chain(e, 13)
    g.chain(13, 14, 15, 16)
    reads(g, "flash_light", 13, ["color.x", "color.y", "color.z"])
    g.tail.append("tset\tlights\t0\t0\t-\t-")
    g.tail += ["tunit\tlights\t13", "tunit\tlights\t15", "tbind\tlights\t13\tlight\t0", "tbind\tlights\t15\tlight\t0"]
    g.tail += [f"tbind\tlights\t15\tcolor.{a}\t{1 + k}" for k, a in enumerate("xyz")]
    g.tail.append("comment\t24\t-20\t-120\t1100\t90\tGoal flash room lights: on each relayed goal, these lights take the "
                  "team colour and blink, then return to their colour at load x the data restore scale.")
    return g


def objects():
    g = Graph(["flash_color"])
    ends = listeners(g, [[("flash_color", 10)], [("flash_color", 12)]])
    smpc(g, "models_on", 13, 440, "SetMaterialPropertyColorNode", "model", 1)
    smpc(g, "props_on", 17, 660, "SetInstanceModelMaterialPropertyNode", "instancemodel", 0)   # type 0: stock's form (GF-P0)
    smpc(g, "models_off", 15, 1100, "SetMaterialPropertyColorNode", "model", 1)
    smpc(g, "props_off", 19, 1320, "SetInstanceModelMaterialPropertyNode", "instancemodel", 0)
    delays(g, 880, 1540)
    for e in ends:
        g.chain(e, 13)
    g.chain(13, 17, 14, 15, 19, 16)
    for n in (13, 17):
        reads(g, "flash_color", n, [f"val.{a}" for a in "xyzw"], "xyzw")
    object_set(g, "models", 1, 13, 15)
    object_set(g, "props", 2, 17, 19)
    g.tail.append("comment\t24\t-20\t-120\t1500\t90\tGoal flash objects: on each relayed goal, the ticked objects' glow "
                  "takes the team colour and blinks, then returns to its authored value.")
    return g


def main():
    check = "--check" in sys.argv
    stale = []
    for name, make in (("goal_flash.graph", core), ("goal_flash_lights.graph", lights), ("goal_flash_objects.graph", objects)):
        text = make().text()
        path = OUT / name
        if check:
            if not path.exists() or path.read_bytes().replace(b"\r\n", b"\n").decode() != text:
                stale.append(name)
        else:
            path.write_bytes(text.encode())
    if stale:
        print("stale, run gen_goal_flash.py: " + ", ".join(stale))
        return 1
    print("aliases unique" + ("; files match" if check else "; written"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
