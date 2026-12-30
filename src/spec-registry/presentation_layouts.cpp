// K1b-b: the presentation and sound tables. Each is one flat record per component; every stock
// file of each type decodes to EOF and re-authors byte-exact (k1b_tables_tests).
//
// Field names for CanvasUI, Sound, Billboard and Decal follow the echomod parsers (Copier and
// Deserializer cited there). ButtonInteract's follow the exe's reflection of SR15ButtonInteractCD
// (docs/formats/button_interact.md): the events are posted on the button's actor;
// "actor.*" at +0xF8 is the reflected buttonmodel (kept under its K0a name; other packets bind it).
// +0x18 carries the button flag bits (TouchOnly 0x10 ... UseBoxScale 0x2000). AmbientSound's follow
// its PC inspector. ButtonInteract +0xF8 (buttonmodel) is the one inline
// same-level nodeid (KITS_K0 K0a-1), laid out as NetGun's actor pair {nodeid, type, pad, component}.
// NetCaptureVolume follows its inspector: shapes, a CTable of CncaConnection
// {nodeid, type} (element inspector "shape"), and capturetimejsonname.
// The payload set follows its inspectors: NetPayload (flags Irreversible 0x10, SlowReverse
// 0x20), NetTrackMover, TrackPoint (flags IsFinalDestination 0x10,
// IsCheckpoint 0x20, IsMajorCheckpoint 0x40). starttrackpoint and nexttrack are inline CncaConnections.

#include "flat_table.hpp"

namespace echo::registry::detail {
namespace {

using VK = ValueKind;

#define ECHO_K1B_BASE_FIELDS                                          \
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},        \
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},        \
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},        \
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},        \
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},        \
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},        \
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4}

constexpr FieldSpec kButtonInteractFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "requiredpressdistance",                 VK::F32, 0x0020, 4},
    {FieldId{22}, "maxpressdistance",                      VK::F32, 0x0024, 4},
    {FieldId{23}, "releasedownmargin",                     VK::F32, 0x0028, 4},
    {FieldId{24}, "releasesidemargin",                     VK::F32, 0x002c, 4},
    {FieldId{25}, "requiredpressangle",                    VK::F32, 0x0030, 4},
    {FieldId{26}, "pad34",                                 VK::U32, 0x0034, 4},
    {FieldId{27}, "attachmodelname",                       VK::Sym, 0x0038, 8},
    {FieldId{28}, "attachjointname",                       VK::Sym, 0x0040, 8},
    {FieldId{29}, "attachrefpointname",                    VK::Sym, 0x0048, 8},
    {FieldId{30}, "triggerminbounds.x",                    VK::F32, 0x0050, 4},
    {FieldId{31}, "triggerminbounds.y",                    VK::F32, 0x0054, 4},
    {FieldId{32}, "triggerminbounds.z",                    VK::F32, 0x0058, 4},
    {FieldId{33}, "triggermaxbounds.x",                    VK::F32, 0x005c, 4},
    {FieldId{34}, "triggermaxbounds.y",                    VK::F32, 0x0060, 4},
    {FieldId{35}, "triggermaxbounds.z",                    VK::F32, 0x0064, 4},
    {FieldId{36}, "modelattachpushdir.x",                  VK::F32, 0x0068, 4},
    {FieldId{37}, "modelattachpushdir.y",                  VK::F32, 0x006c, 4},
    {FieldId{38}, "modelattachpushdir.z",                  VK::F32, 0x0070, 4},
    {FieldId{39}, "modelattachoffset.x",                   VK::F32, 0x0074, 4},
    {FieldId{40}, "modelattachoffset.y",                   VK::F32, 0x0078, 4},
    {FieldId{41}, "modelattachoffset.z",                   VK::F32, 0x007c, 4},
    {FieldId{42}, "buttonbox.position.x",                  VK::F32, 0x0080, 4},
    {FieldId{43}, "buttonbox.position.y",                  VK::F32, 0x0084, 4},
    {FieldId{44}, "buttonbox.position.z",                  VK::F32, 0x0088, 4},
    {FieldId{45}, "buttonbox.orientation.x",               VK::F32, 0x008c, 4},
    {FieldId{46}, "buttonbox.orientation.y",               VK::F32, 0x0090, 4},
    {FieldId{47}, "buttonbox.orientation.z",               VK::F32, 0x0094, 4},
    {FieldId{48}, "buttonbox.orientation.w",               VK::F32, 0x0098, 4},
    {FieldId{49}, "buttonbox.halfsize.x",                  VK::F32, 0x009c, 4},
    {FieldId{50}, "buttonbox.halfsize.y",                  VK::F32, 0x00a0, 4},
    {FieldId{51}, "buttonbox.halfsize.z",                  VK::F32, 0x00a4, 4},
    {FieldId{52}, "buttonboxpushtransform.orientation.x",  VK::F32, 0x00a8, 4},
    {FieldId{53}, "buttonboxpushtransform.orientation.y",  VK::F32, 0x00ac, 4},
    {FieldId{54}, "buttonboxpushtransform.orientation.z",  VK::F32, 0x00b0, 4},
    {FieldId{55}, "buttonboxpushtransform.orientation.w",  VK::F32, 0x00b4, 4},
    {FieldId{56}, "buttonboxpushtransform.position.x",     VK::F32, 0x00b8, 4},
    {FieldId{57}, "buttonboxpushtransform.position.y",     VK::F32, 0x00bc, 4},
    {FieldId{58}, "buttonboxpushtransform.position.z",     VK::F32, 0x00c0, 4},
    {FieldId{59}, "buttonboxpushtransform.scale",          VK::F32, 0x00c4, 4},
    {FieldId{60}, "pressstartedevent",                     VK::Sym, 0x00c8, 8},
    {FieldId{61}, "pressedevent",                          VK::Sym, 0x00d0, 8},
    {FieldId{62}, "releasedevent",                         VK::Sym, 0x00d8, 8},
    {FieldId{63}, "fullydepressedevent",                   VK::Sym, 0x00e0, 8},
    {FieldId{64}, "debugcolor.r",                          VK::F32, 0x00e8, 4},
    {FieldId{65}, "debugcolor.g",                          VK::F32, 0x00ec, 4},
    {FieldId{66}, "debugcolor.b",                          VK::F32, 0x00f0, 4},
    {FieldId{67}, "debugcolor.a",                          VK::F32, 0x00f4, 4},
    {FieldId{68}, "actor.nodeid",                          VK::Sym, 0x00f8, 8},
    {FieldId{69}, "actor.type",                            VK::U32, 0x0100, 4},
    {FieldId{70}, "actor.pad12",                           VK::U32, 0x0104, 4},
    {FieldId{71}, "actor.component",                       VK::Sym, 0x0108, 8},
    {FieldId{72}, "readysceneset",                         VK::Sym, 0x0110, 8},
    {FieldId{73}, "pressedsceneset",                       VK::Sym, 0x0118, 8},
    {FieldId{74}, "disabledsceneset",                      VK::Sym, 0x0120, 8},
};

constexpr FieldSpec kCanvasUiFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "uiasset",           VK::Sym, 0x0020, 8},
    {FieldId{22}, "scalemin",          VK::F32, 0x0028, 4},
    {FieldId{23}, "scalemax",          VK::F32, 0x002c, 4},
    {FieldId{24}, "pixels",            VK::F32, 0x0030, 4},
    {FieldId{25}, "applyscaletomodel", VK::U32, 0x0034, 4},
    {FieldId{26}, "alwaysvisible",     VK::U32, 0x0038, 4},
    {FieldId{27}, "earlyallocation",   VK::U32, 0x003c, 4},
    {FieldId{28}, "transform",         VK::Sym, 0x0040, 8},
    {FieldId{29}, "model",             VK::Sym, 0x0048, 8},
    {FieldId{30}, "texture",           VK::Sym, 0x0050, 8},
};

constexpr FieldSpec kSoundFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "orientation.x",      VK::F32, 0x0020, 4},
    {FieldId{22}, "orientation.y",      VK::F32, 0x0024, 4},
    {FieldId{23}, "orientation.z",      VK::F32, 0x0028, 4},
    {FieldId{24}, "orientation.w",      VK::F32, 0x002c, 4},
    {FieldId{25}, "position.x",         VK::F32, 0x0030, 4},
    {FieldId{26}, "position.y",         VK::F32, 0x0034, 4},
    {FieldId{27}, "position.z",         VK::F32, 0x0038, 4},
    {FieldId{28}, "scale",              VK::F32, 0x003c, 4},
    {FieldId{29}, "transform",          VK::Sym, 0x0040, 8},
    {FieldId{30}, "usetransformoffset", VK::U32, 0x0048, 4},
    {FieldId{31}, "pad76",              VK::U32, 0x004c, 4},
};

constexpr FieldSpec kBillboardFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "transform",       VK::Sym, 0x0020, 8},
    {FieldId{22}, "target.name",     VK::Sym, 0x0028, 8},
    {FieldId{23}, "target.actor",    VK::Sym, 0x0030, 8},
    {FieldId{24}, "targettransform", VK::Sym, 0x0038, 8},
    {FieldId{25}, "up.x",            VK::F32, 0x0040, 4},
    {FieldId{26}, "up.y",            VK::F32, 0x0044, 4},
    {FieldId{27}, "up.z",            VK::F32, 0x0048, 4},
    {FieldId{28}, "pad76",           VK::U32, 0x004c, 4},
};

constexpr FieldSpec kAmbientSoundFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "soundevent",    VK::U32, 0x0020, 4},
    {FieldId{22}, "loddistance",   VK::F32, 0x0024, 4},
    {FieldId{29}, "spline.degree", VK::U32, 0x0108, 4},
    {FieldId{30}, "spline.form",   VK::U32, 0x010c, 4},
    {FieldId{31}, "rtpcname",      VK::U32, 0x0110, 4},
    {FieldId{32}, "pad114",        VK::U32, 0x0114, 4},
};

constexpr FieldSpec kFloatFields[] = {
    {FieldId{16}, "value", VK::F32, 0, 4},
};

constexpr FieldSpec kConnectionFields[] = {
    {FieldId{16}, "shape.nodeid", VK::Sym, 0, 8},
    {FieldId{17}, "shape.type",   VK::U32, 8, 4},
    {FieldId{18}, "shape.pad",    VK::U32, 12, 4},
};

constexpr FieldSpec kVec3Fields[] = {
    {FieldId{16}, "value", VK::Vec3, 0, 12},
};

constexpr FieldSpec kDecalFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "colormap",                        VK::Sym, 0x0020, 8},
    {FieldId{22}, "normalmap",                       VK::Sym, 0x0028, 8},
    {FieldId{23}, "componentsmap",                   VK::Sym, 0x0030, 8},
    {FieldId{24}, "emissivemap",                     VK::Sym, 0x0038, 8},
    {FieldId{25}, "opacitymap",                      VK::Sym, 0x0040, 8},
    {FieldId{26}, "emissivetint.r",                  VK::F32, 0x0048, 4},
    {FieldId{27}, "emissivetint.g",                  VK::F32, 0x004c, 4},
    {FieldId{28}, "emissivetint.b",                  VK::F32, 0x0050, 4},
    {FieldId{29}, "emissiveintensity",               VK::F32, 0x0054, 4},
    {FieldId{30}, "opacity",                         VK::F32, 0x0058, 4},
    {FieldId{31}, "diffuseopacity",                  VK::F32, 0x005c, 4},
    {FieldId{32}, "normalopacity",                   VK::F32, 0x0060, 4},
    {FieldId{33}, "specularopacity",                 VK::F32, 0x0064, 4},
    {FieldId{34}, "colormapprops.uscrollspeed",      VK::F32, 0x0068, 4},
    {FieldId{35}, "colormapprops.vscrollspeed",      VK::F32, 0x006c, 4},
    {FieldId{36}, "colormapprops.uscale",            VK::F32, 0x0070, 4},
    {FieldId{37}, "colormapprops.vscale",            VK::F32, 0x0074, 4},
    {FieldId{38}, "colormapprops.uoffset",           VK::F32, 0x0078, 4},
    {FieldId{39}, "colormapprops.voffset",           VK::F32, 0x007c, 4},
    {FieldId{40}, "normalmapprops.uscrollspeed",     VK::F32, 0x0080, 4},
    {FieldId{41}, "normalmapprops.vscrollspeed",     VK::F32, 0x0084, 4},
    {FieldId{42}, "normalmapprops.uscale",           VK::F32, 0x0088, 4},
    {FieldId{43}, "normalmapprops.vscale",           VK::F32, 0x008c, 4},
    {FieldId{44}, "normalmapprops.uoffset",          VK::F32, 0x0090, 4},
    {FieldId{45}, "normalmapprops.voffset",          VK::F32, 0x0094, 4},
    {FieldId{46}, "componentsmapprops.uscrollspeed", VK::F32, 0x0098, 4},
    {FieldId{47}, "componentsmapprops.vscrollspeed", VK::F32, 0x009c, 4},
    {FieldId{48}, "componentsmapprops.uscale",       VK::F32, 0x00a0, 4},
    {FieldId{49}, "componentsmapprops.vscale",       VK::F32, 0x00a4, 4},
    {FieldId{50}, "componentsmapprops.uoffset",      VK::F32, 0x00a8, 4},
    {FieldId{51}, "componentsmapprops.voffset",      VK::F32, 0x00ac, 4},
    {FieldId{52}, "emissivemapprops.uscrollspeed",   VK::F32, 0x00b0, 4},
    {FieldId{53}, "emissivemapprops.vscrollspeed",   VK::F32, 0x00b4, 4},
    {FieldId{54}, "emissivemapprops.uscale",         VK::F32, 0x00b8, 4},
    {FieldId{55}, "emissivemapprops.vscale",         VK::F32, 0x00bc, 4},
    {FieldId{56}, "emissivemapprops.uoffset",        VK::F32, 0x00c0, 4},
    {FieldId{57}, "emissivemapprops.voffset",        VK::F32, 0x00c4, 4},
    {FieldId{58}, "opacitymapprops.uscrollspeed",    VK::F32, 0x00c8, 4},
    {FieldId{59}, "opacitymapprops.vscrollspeed",    VK::F32, 0x00cc, 4},
    {FieldId{60}, "opacitymapprops.uscale",          VK::F32, 0x00d0, 4},
    {FieldId{61}, "opacitymapprops.vscale",          VK::F32, 0x00d4, 4},
    {FieldId{62}, "opacitymapprops.uoffset",         VK::F32, 0x00d8, 4},
    {FieldId{63}, "opacitymapprops.voffset",         VK::F32, 0x00dc, 4},
    {FieldId{64}, "xfadestart",                      VK::F32, 0x00e0, 4},
    {FieldId{65}, "xfadeend",                        VK::F32, 0x00e4, 4},
    {FieldId{66}, "yfadestart",                      VK::F32, 0x00e8, 4},
    {FieldId{67}, "yfadeend",                        VK::F32, 0x00ec, 4},
    {FieldId{68}, "sortpriority",                    VK::U32, 0x00f0, 2},
    {FieldId{69}, "category",                        VK::U32, 0x00f2, 2},
    {FieldId{70}, "fadeoutdist",                     VK::F32, 0x00f4, 4},
    {FieldId{71}, "fadedist",                        VK::F32, 0x00f8, 4},
    {FieldId{72}, "mask",                            VK::U32, 0x00fc, 2},
    {FieldId{73}, "opacityflags",                    VK::U32, 0x00fe, 2},
    {FieldId{74}, "autoscalebase.x",                 VK::F32, 0x0100, 4},
    {FieldId{75}, "autoscalebase.y",                 VK::F32, 0x0104, 4},
    {FieldId{76}, "decalscale",                      VK::F32, 0x0108, 4},
    {FieldId{77}, "rotation",                        VK::F32, 0x010c, 4},
    {FieldId{78}, "uvscale.u",                       VK::F32, 0x0110, 4},
    {FieldId{79}, "uvscale.v",                       VK::F32, 0x0114, 4},
    {FieldId{80}, "uvoffset.u",                      VK::F32, 0x0118, 4},
    {FieldId{81}, "uvoffset.v",                      VK::F32, 0x011c, 4},
    {FieldId{82}, "transform",                       VK::Sym, 0x0120, 8},
};

constexpr FieldSpec kCaptureVolumeFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "capturetimejsonname", VK::Sym, 0x58, 8},
};

constexpr FieldSpec kPayloadFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "maxmps",        VK::F32, 0x20, 4},
    {FieldId{22}, "accmpss",       VK::F32, 0x24, 4},
    {FieldId{23}, "revdelays",     VK::F32, 0x28, 4},
    {FieldId{24}, "att1mult",      VK::F32, 0x2c, 4},
    {FieldId{25}, "att2mult",      VK::F32, 0x30, 4},
    {FieldId{26}, "att3mult",      VK::F32, 0x34, 4},
    {FieldId{27}, "att4mult",      VK::F32, 0x38, 4},
    {FieldId{28}, "revmult",       VK::F32, 0x3c, 4},
    {FieldId{29}, "revmultperdef", VK::F32, 0x40, 4},
    {FieldId{30}, "slowrevscale",  VK::F32, 0x44, 4},
};

constexpr FieldSpec kTrackMoverFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "starttrackpoint.nodeid", VK::Sym, 0x20, 8},
    {FieldId{22}, "starttrackpoint.type",   VK::U32, 0x28, 4},
    {FieldId{23}, "starttrackpoint.pad",    VK::U32, 0x2c, 4},
};

constexpr FieldSpec kTrackPointFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "completionevent",  VK::Sym, 0x20, 8},
    {FieldId{22}, "nexttrack.nodeid", VK::Sym, 0x28, 8},
    {FieldId{23}, "nexttrack.type",   VK::U32, 0x30, 4},
    {FieldId{24}, "nexttrack.pad",    VK::U32, 0x34, 4},
};

#undef ECHO_K1B_BASE_FIELDS

constexpr ElementSpec kButtonInteractRecord{"SR15ButtonInteractCD::SProperties", 296, 8, kButtonInteractFields, {}, {}};
constexpr ElementSpec kCanvasUiRecord{"SCanvasUICD::SProperties", 88, 8, kCanvasUiFields, {}, {}};
constexpr ElementSpec kSoundRecord{"SSoundCD::SProperties", 80, 8, kSoundFields, {}, {}};
constexpr ElementSpec kBillboardRecord{"SBillboardCD::SProperties", 80, 8, kBillboardFields, {}, {}};
constexpr ElementSpec kChildElements[] = {
    {"float", 4, 4, kFloatFields, {}, {}},
    {"C3Vector", 12, 4, kVec3Fields, {}, {}},
    {"CncaConnection", 16, 8, kConnectionFields, {}, {}},
};
// SSplineData at +0x28: four CTables, then degree and form (as its PC inspector reads them). Ids 23-28 were
// the carried descriptors and words this replaces; they stay retired so an old value never decodes
// as one of these.
constexpr ChildTableSpec kAmbientSoundChildren[] = {
    {"KnotVector", 0x28, 0},
    {"controlpoints", 0x60, 1},
    {"samples", 0x98, 1},
    {"derivatives", 0xd0, 1},
};
constexpr ElementSpec kAmbientSoundRecord{"SAmbientSoundCD::SProperties", 280, 8, kAmbientSoundFields,
                                          kAmbientSoundChildren, {}};
constexpr ChildTableSpec kCaptureVolumeChildren[] = {{"shapes", 0x20, 2}};
constexpr ElementSpec kCaptureVolumeRecord{"SR15NetCaptureVolumeCD::SProperties", 96, 8, kCaptureVolumeFields,
                                           kCaptureVolumeChildren, {}};
constexpr ElementSpec kPayloadRecord{"SR15NetPayloadCD::SProperties", 72, 8, kPayloadFields, {}, {}};
constexpr ElementSpec kTrackMoverRecord{"SR15NetTrackMoverCD::SProperties", 48, 8, kTrackMoverFields, {}, {}};
constexpr ElementSpec kTrackPointRecord{"SR15TrackPointCD::SProperties", 56, 8, kTrackPointFields, {}, {}};
constexpr ElementSpec kDecalRecord{"SDecalCD::SProperties", 296, 8, kDecalFields, {}, {}};

constexpr FlatTable kTables[] = {
    {"CR15ButtonInteractCRWin10",
     "CComponentResource<NRadGame::SR15ButtonInteractCD,0> = CTableXT<SProperties>", &kButtonInteractRecord},
    {"CCanvasUICRWin10", "CComponentResource<NRadEngine::SCanvasUICD,0> = CTableXT<SProperties>", &kCanvasUiRecord},
    {"CSoundCRWin10", "CComponentResource<NRadEngine::SSoundCD,0> = CTableXT<SProperties>", &kSoundRecord},
    {"CBillboardCRWin10", "CComponentResource<NRadEngine::SBillboardCD,0> = CTableXT<SProperties>", &kBillboardRecord},
    {"CAmbientSoundCRWin10", "CComponentResource<NRadEngine::SAmbientSoundCD,0> = CTableXT<SProperties>",
     &kAmbientSoundRecord},
    {"CDecalCRWin10", "CComponentResource<NRadEngine::SDecalCD,0> = CTableXT<SProperties>", &kDecalRecord},
    {"CR15NetCaptureVolumeCRWin10",
     "CComponentResource<NRadGame::SR15NetCaptureVolumeCD,0> = CTableXT<SProperties>", &kCaptureVolumeRecord},
    {"CR15NetPayloadCRWin10", "CComponentResource<NRadGame::SR15NetPayloadCD,0> = CTableXT<SProperties>",
     &kPayloadRecord},
    {"CR15NetTrackMoverCRWin10", "CComponentResource<NRadGame::SR15NetTrackMoverCD,0> = CTableXT<SProperties>",
     &kTrackMoverRecord},
    {"CR15TrackPointCRWin10", "CComponentResource<NRadGame::SR15TrackPointCD,0> = CTableXT<SProperties>",
     &kTrackPointRecord},
};

}  // namespace

FlatTableGroup presentation_table_group() noexcept { return {kTables, kChildElements}; }

}  // namespace echo::registry::detail
