#include <echo/renderer/recovery.hpp>
#include <echo/renderer/preview.hpp>

#include <algorithm>
#include <array>
#include <atomic>

namespace echo::render {
namespace {

// tools/check_rnd_recovery.py keeps this two-way equal to the "RND." literals under src/renderer (this file aside).
constexpr std::array kRows = std::to_array<RecoveryRow>({
    {"RND.BALL.ALLOC", Recovery::DegradeFeature, "the material ball"},
    {"RND.BALL.EMPTY", Recovery::DegradeFeature, "the material ball"},
    {"RND.BALL.MAP", Recovery::DegradeFeature, "the material ball"},
    {"RND.BALL.UNDRAWN", Recovery::DegradeFeature, "the material ball"},
    {"RND.CAPTURE.ALLOC", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.BUSY", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.IDALLOC", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.IDMAP", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.IDS", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.LOST", Recovery::RebuildDevice, ""},
    {"RND.CAPTURE.MAP", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.NOT_RESIDENT", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.SRCALLOC", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.SRCMAP", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.TICKET", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.TIMEOUT", Recovery::InternalGuard, ""},
    {"RND.CAPTURE.UNSUPPORTED", Recovery::InternalGuard, ""},
    {"RND.CASCADE.ALLOC", Recovery::DegradeFeature, "sun shadows"},
    {"RND.COLLISION.PSO", Recovery::DegradeFeature, "the collision view"},
    {"RND.COLLISION.ROOT", Recovery::DegradeFeature, "the collision view"},
    {"RND.COLLISION.UPLOAD", Recovery::DegradeFeature, "the collision view"},
    {"RND.DECAL.UNPOSED", Recovery::SkipItem, "placement"},
    {"RND.DECALS.ALLOC", Recovery::DegradeFeature, "decals"},
    {"RND.DEVICE.ALLOCATOR", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.CB", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.CBMAP", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.EVENT", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.FACTORY", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.FENCE", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.GBV", Recovery::InternalGuard, ""},
    {"RND.DEVICE.HEAPS", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.LIST", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.NONE", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.QUERYBUF", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.QUERYHEAP", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.QUEUE", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.REMOVED", Recovery::RebuildDevice, ""},
    {"RND.DEVICE.WARP", Recovery::RebuildDevice, ""},
    {"RND.FRAME.CLOSE", Recovery::InternalGuard, ""},
    {"RND.FRAME.HEAP", Recovery::InternalGuard, ""},
    {"RND.FRAME.LOST", Recovery::RebuildDevice, ""},
    {"RND.FRAME.PRESENT", Recovery::RebuildDevice, ""},
    {"RND.FRAME.RANGE", Recovery::InternalGuard, ""},
    {"RND.FRAME.REFUSED", Recovery::InternalGuard, ""},
    {"RND.FRAME.SLOTS", Recovery::InternalGuard, ""},
    {"RND.FRAME.TIMEOUT", Recovery::RebuildDevice, ""},
    {"RND.GEOM.ALLOC", Recovery::InternalGuard, ""},
    {"RND.GEOM.MAP", Recovery::InternalGuard, ""},
    {"RND.GI.ALLOC", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.LAYER", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.OCCLUSION", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.OFF", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.ON", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.PREPARED", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.QUEUE", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GI.UNADDRESSABLE", Recovery::DegradeFeature, "baked lighting"},
    {"RND.GIZMO_WIRE.PSO", Recovery::DegradeFeature, "gizmo wires"},
    {"RND.GIZMO_WIRE.ROOT", Recovery::DegradeFeature, "gizmo wires"},
    {"RND.GIZMO_WIRE.UPLOAD", Recovery::DegradeFeature, "gizmo wires"},
    {"RND.LAYERS.ALLOC", Recovery::DegradeFeature, "layer tinting"},
    {"RND.LIGHTS.ALLOC", Recovery::DegradeFeature, "placed lights"},
    {"RND.LOOK.NOT_APPLIED", Recovery::DegradeFeature, "the level's look"},
    {"RND.MAT.BATCHES", Recovery::SkipItem, "material"},
    {"RND.MAT.DECODE", Recovery::SkipItem, "material"},
    {"RND.MAT.NAME.LAYER", Recovery::SkipItem, "material"},
    {"RND.MAT.NAME.UNRECOVERED", Recovery::SkipItem, "material"},
    {"RND.MESH.ALLOC", Recovery::SkipItem, "mesh"},
    {"RND.MESH.DECODE", Recovery::SkipItem, "mesh"},
    {"RND.MESH.EMPTY", Recovery::SkipItem, "mesh"},
    {"RND.MESH.EXTEND", Recovery::SkipItem, "mesh"},
    {"RND.MESH.MAP", Recovery::SkipItem, "mesh"},
    {"RND.MESHLIST.DECODE", Recovery::SkipItem, "mesh"},
    {"RND.MESHLIST.EMPTY", Recovery::SkipItem, "mesh"},
    {"RND.MUTANT", Recovery::InternalGuard, ""},
    {"RND.PASSES.ALLOC", Recovery::InternalGuard, ""},
    {"RND.PRESENT.NOWINDOW", Recovery::RebuildDevice, ""},
    {"RND.PROBE.UPLOAD", Recovery::DegradeFeature, "reflection probes"},
    {"RND.PSO.BLOOM", Recovery::DegradeFeature, "bloom"},
    {"RND.PSO.CASCADE", Recovery::DegradeFeature, "sun shadows"},
    {"RND.PSO.DEPTH", Recovery::InternalGuard, ""},
    {"RND.PSO.DEPTHCLIP", Recovery::InternalGuard, ""},
    {"RND.PSO.FACE", Recovery::DegradeFeature, "face picking"},
    {"RND.PSO.FORWARD", Recovery::InternalGuard, ""},
    {"RND.PSO.OUTLINE", Recovery::DegradeFeature, "the selection outline"},
    {"RND.PSO.OVERLAY", Recovery::DegradeFeature, "overlays"},
    {"RND.PSO.RESOLVE", Recovery::InternalGuard, ""},
    {"RND.PSO.ROOT", Recovery::InternalGuard, ""},
    {"RND.PSO.TIMEOUT", Recovery::InternalGuard, ""},
    {"RND.RENDER.NODOC", Recovery::InternalGuard, ""},
    {"RND.RENDERTO.FORMAT", Recovery::InternalGuard, ""},
    {"RND.RENDERTO.VIEW", Recovery::InternalGuard, ""},
    {"RND.SCENE.ALLOC", Recovery::InternalGuard, ""},
    {"RND.SCENEMESH.DECODE", Recovery::SkipItem, "mesh"},
    {"RND.SSL.DECODE", Recovery::SkipItem, "shader"},
    {"RND.SSL.NOLEVEL", Recovery::SkipItem, "shader"},
    {"RND.SSL.SPAN", Recovery::SkipItem, "shader"},
    {"RND.SSL.SSDECODE", Recovery::SkipItem, "shader"},
    {"RND.SYNC.SIGNAL", Recovery::RebuildDevice, ""},
    {"RND.SYNC.TIMEOUT", Recovery::RebuildDevice, ""},
    {"RND.TARGET.ALLOC", Recovery::InternalGuard, ""},
    {"RND.TEX.ALLOC", Recovery::SkipItem, "texture"},
    {"RND.TEX.DECODE", Recovery::SkipItem, "texture"},
    {"RND.TEX.EMPTY", Recovery::SkipItem, "texture"},
    {"RND.TEX.HEAP", Recovery::SkipItem, "texture"},
    {"RND.TEX.MIPS", Recovery::SkipItem, "texture"},
    {"RND.TEX.NOTEXELS", Recovery::SkipItem, "texture"},
    {"RND.TEX.REFUSED", Recovery::SkipItem, "texture"},
    {"RND.TEX.STAGE", Recovery::SkipItem, "texture"},
    {"RND.TEX.STAGEMAP", Recovery::SkipItem, "texture"},
    {"RND.UPLOAD.ALLOC", Recovery::InternalGuard, ""},
    {"RND.UPLOAD.MAP", Recovery::InternalGuard, ""},
    {"RND.VOLUME.ALLOC", Recovery::DegradeFeature, "light volumes"},
    {"RND.VOLUME.OFF", Recovery::DegradeFeature, "light volumes"},
    {"RND.VOLUME.ON", Recovery::DegradeFeature, "light volumes"},
    {"RND.VOLUME.STATIC", Recovery::DegradeFeature, "light volumes"},
    {"RND.VOLUME_LIGHT.PSO", Recovery::DegradeFeature, "light shafts"},
    {"RND.VOLUME_LIGHT.ROOT", Recovery::DegradeFeature, "light shafts"},
    {"RND.VOLUME_LIGHT.UPLOAD", Recovery::DegradeFeature, "light shafts"},
    {"RND.WINDOW.BUFFER", Recovery::RebuildDevice, ""},
    {"RND.WINDOW.NODEVICE", Recovery::RebuildDevice, ""},
    {"RND.WINDOW.NULL", Recovery::RebuildDevice, ""},
    {"RND.WINDOW.RESIZE", Recovery::RebuildDevice, ""},
    {"RND.WINDOW.SWAPCHAIN", Recovery::RebuildDevice, ""},
    {"RND.WINDOW.SWAPCHAIN3", Recovery::RebuildDevice, ""},
});

static_assert(std::is_sorted(kRows.begin(), kRows.end(), [](const RecoveryRow& a, const RecoveryRow& b) { return a.code < b.code; }));

std::atomic<u64> g_gpu_generation{0};

}  // namespace

std::span<const RecoveryRow> recovery_table() {
    const std::span<const RecoveryRow> all(kRows);
    return g_mutant_recovery_drop_row ? all.first(all.size() - 1) : all;
}

const RecoveryRow* recovery_of(std::string_view code) {
    const std::span<const RecoveryRow> rows = recovery_table();
    const auto it = std::lower_bound(rows.begin(), rows.end(), code, [](const RecoveryRow& row, std::string_view c) { return row.code < c; });
    return it != rows.end() && it->code == code ? &*it : nullptr;
}

std::string recovery_text(const RecoveryRow& row, std::string_view item) {
    std::string text;
    switch (row.how) {
    case Recovery::RebuildDevice:
        text = "The graphics driver restarted. The view was rebuilt; your map is unchanged.";
        break;
    case Recovery::DegradeFeature:
        text = "The view turned off " + std::string(row.feature) + " for this session: the graphics card could not set it up. "
               "Your map and export are not affected.";
        break;
    case Recovery::SkipItem:
        text = "Not drawn in the view: " + (item.empty() ? std::string("one object") : std::string(item)) + " (its "
               + std::string(row.feature) + " could not be read). Export is not affected.";
        break;
    case Recovery::InternalGuard:
        text = "The view skipped a step it could not finish. Your map is unchanged; the editor log has the details.";
        break;
    }
    if (g_mutant_recovery_hex_text) text += " (0x887A0005)";
    return text;
}

void bump_gpu_generation() noexcept { g_gpu_generation.fetch_add(1, std::memory_order_release); }

u64 gpu_generation() noexcept { return g_gpu_generation.load(std::memory_order_acquire); }

}  // namespace echo::render
