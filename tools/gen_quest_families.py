"""Generate src/quest/quest_families.inc, the census type -> QUEST_PLAN §3.2 family table.

Reads quest_census.py's roster.tsv (default: the app cache it writes to). A type gets its family from FAMILY_OF by
name. Only an L or L-provisional component table (a name ending in "CR") may fall through to F1; every other type,
whatever its class, must be listed, so a new census type with no family is refused rather than guessed.
A FAMILY_OF name the census no longer has is refused too.

The output holds type names and rad_hash values only, the same kind of content as platform_types.inc.
--check compares a fresh generation with the committed file instead of writing it.
"""
import argparse
import importlib.util
import os
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUTPUT = REPO / "src" / "quest" / "quest_families.inc"
SIDECAR = "#gpu"
F1_DEFAULT_CLASSES = ("L", "L-provisional")

FAMILY_OF = {
    # F1: listed only where the class would not let the type fall through (LAYOUT_UNPROVEN, not combat).
    "CR15NetActorCR": "F1", "CModelLODCR": "F1", "CR15PlayerBroadcasterCR": "F1",
    "CJsonResource": "F1", "CRadSourceResource": "F1", "CRxMaterialFXResource": "F1",
    # F2: engine-present, corpus-absent, not combat.
    "CR15TriggerCR": "F2", "CR15PlatformCR": "F2", "CR15TrackPointCR": "F2", "CR15CollisionCR": "F2",
    "CComponentLODZoneCR": "F2", "CR15NetBitFieldCR": "F2", "CR15NetDebugDrawCR": "F2", "CR15NetFollowPlayerCR": "F2",
    # F3: combat, E1 and the 12 LAYOUT_UNPROVEN CR15Net* tables (header word +48).
    "CR15NetAimAssistCR": "F3", "CR15NetAutoTargetCR": "F3", "CR15NetBulletCR": "F3", "CR15NetCaptureVolumeCR": "F3",
    "CR15NetDynamicCoverCR": "F3", "CR15NetGunCR": "F3", "CR15NetKillTickerCR": "F3", "CR15NetMagazineCR": "F3",
    "CR15NetPayloadCR": "F3", "CR15NetTrackMoverCR": "F3",
    "CR15NetBoosterCR": "F3", "CR15NetBotAnimCR": "F3", "CR15NetBotCR": "F3", "CR15NetHealBubbleCR": "F3",
    "CR15NetHealBubbleTargetCR": "F3", "CR15NetHoloBitCR": "F3", "CR15NetMagazinePouchCR": "F3",
    "CR15NetPlayerEquipmentCR": "F3", "CR15NetPropertyModifiersCR": "F3", "CR15NetSensorCR": "F3",
    "CR15NetSocialInteractCR": "F3", "CR15NetVoipReceiverCR": "F3",
    # F4
    "StreamingScript": "F4", "CScriptResource": "F4",
    # F5
    "CGInstancedModelResource": "F5", "CGInstancedModelResource#gpu": "F5", "CGMeshListResource": "F5",
    "CGMeshListResource#gpu": "F5", "CBVHResource": "F5", "COccluderMeshResource": "F5", "COccluderMeshCR": "F5",
    "CMaterialTypesBVHResource": "F5", "CSVOResource": "F5", "CSVOVolumeCR": "F5", "CLevelAABBCR": "F5",
    "CStaticInstanceModelCR": "F5", "CQuantizerResource": "F5",
    # F5s
    "CGStaticInstanceResource": "F5s", "CGStaticInstanceResource#gpu": "F5s",
    # F6
    "CGMaterialResource": "F6", "CGShaderSetResource": "F6", "CGShaderSetResource#gpu": "F6",
    "CGStandaloneShaderResource": "F6", "CGStandaloneShaderResource#gpu": "F6",
    # F7
    "cgtextureresource": "F7", "cgtextureresource#gpu": "F7", "RawTexturePackfile": "F7",
    "CGTextureStreamingResource": "F7", "CTextureStreamingCR": "F7", "CTextureOverrideCR": "F7",
    # F8
    "CGLightMapResource": "F8", "CGLightMapResource#gpu": "F8", "CGReflectionProbeResource": "F8",
    "CGReflectionProbeResource#gpu": "F8",
    # F9
    "CGFSEffectsResource": "F9", "CGFSEffectsVolumeResource": "F9", "CGSceneResource": "F9", "CLensResource": "F9",
    "CLensConfigResource": "F9",
    # F10
    "CGParticleEffectResource": "F10", "CGParticleEffectResource#gpu": "F10", "CGParticleGraphResource": "F10",
    "CGParticleGraphResource#gpu": "F10", "CDecalCR": "F10", "CParticleEffectCR": "F10",
    # F11
    "CPhysicsResource": "F11", "CPhysicsCR": "F11", "CR15NetPhysicsCR": "F11",
    # F12
    "CUICanvasResource": "F12", "CCanvasUICR": "F12", "CSharedCanvasUICR": "F12", "CTTFontResource": "F12",
    "CLanguageTableResource": "F12", "CSettingsUIResource": "F12",
    # F13
    "CWWiseSoundBankResource": "F13", "CSoundCR": "F13", "CAmbientSoundCR": "F13",
    # F14
    "canimsetresource": "F14", "CAnimationCR": "F14", "CCharacterAnimationCR": "F14", "CSkeletonResource": "F14",
    # F15
    "carchiveresource": "F15", "CGameLevelInfoResource": "F15", "CGameLevelResource": "F15",
    "CGVisibilityResource": "F15", "CComponentSpaceResource": "F15", "CActorDataResource": "F15",
}


def load_rad_hash():
    spec = importlib.util.spec_from_file_location("quest_census", Path(__file__).with_name("quest_census.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.rad_hash


def default_census():
    return Path(os.environ.get("LOCALAPPDATA", "")) / "EchoConstruct" / "cache" / "quest" / "roster.tsv"


def read_classes(path):
    """{census type name: class}; sidecars keep their '#gpu' suffix."""
    classes, header = {}, None
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if header is None:
            header = cols
            continue
        row = dict(zip(header, cols))
        classes[row["type"]] = row["class"]
    return classes


def assign(classes, rad_hash):
    """(rows, errors): rows are sorted (win10 hash, family, sidecar, base name)."""
    rows, errors = [], []
    for name, cls in sorted(classes.items()):
        family = FAMILY_OF.get(name)
        if family is None and cls in F1_DEFAULT_CLASSES and name.endswith("CR"):
            family = "F1"
        if family is None:
            errors.append("%s (class %s): no family; add it to FAMILY_OF" % (name, cls))
            continue
        sidecar = name.endswith(SIDECAR)
        base = name[:-len(SIDECAR)] if sidecar else name
        rows.append((rad_hash(base + ("Win10gpu" if sidecar else "Win10")), family, sidecar, base))
    errors += ["%s: listed in FAMILY_OF but not in the census" % n for n in sorted(set(FAMILY_OF) - set(classes))]
    rows.sort()
    errors += ["duplicate Win10 hash %016X (%s, %s)" % (a[0], a[3], b[3]) for a, b in zip(rows, rows[1:]) if a[0] == b[0]]
    return rows, errors


def render(rows):
    lines = ["// Generated by tools/gen_quest_families.py from the Quest census (roster.tsv) type names:",
             "// {rad_hash(<name>Win10) or rad_hash(<name>Win10gpu), family, sidecar, name}. Sorted by hash.",
             "// %d types, %d sidecars." % (sum(not r[2] for r in rows), sum(r[2] for r in rows)),
             "constexpr FamilyType kFamilyTypes[] = {"]
    lines += ['    {0x%016XULL, Family::%s, %s, "%s"},' % (h, f, "true" if s else "false", n) for h, f, s, n in rows]
    lines.append("};")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--census", help="roster.tsv; default %%LOCALAPPDATA%%/EchoConstruct/cache/quest/roster.tsv")
    parser.add_argument("--check", action="store_true", help="fail if the committed table differs from a fresh one")
    args = parser.parse_args()
    census = Path(args.census) if args.census else default_census()
    if not census.is_file():
        print("FAIL no census table at %s: run tools/quest_census.py first" % census)
        return 1
    rows, errors = assign(read_classes(census), load_rad_hash())
    for e in errors:
        print("FAIL " + e)
    if errors:
        return 1
    text = render(rows)
    if args.check:
        committed = OUTPUT.read_text(encoding="utf-8") if OUTPUT.is_file() else ""
        if committed.replace("\r\n", "\n") != text:
            print("FAIL %s differs from a fresh generation; rerun tools/gen_quest_families.py" % OUTPUT.relative_to(REPO))
            return 1
        print("PASS quest_families.inc matches the census (%d rows)" % len(rows))
        return 0
    with open(OUTPUT, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    print("wrote %s: %d rows" % (OUTPUT.relative_to(REPO), len(rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
