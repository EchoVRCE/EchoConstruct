#include "map_pictures.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/session.hpp>

#include "../../importers/mesh/png.hpp"
#include "commands.hpp"
#include "panels.hpp"
#include "publish_meta.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

constexpr u32    kFirstTile = kLibraryThumbnailTiles + kSurfacePictureTiles;
constexpr u32    kTileEdge = 128;
constexpr double kCheckEvery = 2.0;

struct Tile {
    fs::path           of;
    fs::file_time_type written{};
    double             checked_at{-kCheckEvery};
    int                drawn_frame{-1};
    float              width{}, height{};   // the part of the tile the picture covers, 0 to 1; 0: it has none
};
std::array<Tile, kHomeThumbnailTiles> g_tiles;
int                                   g_decoded_frame = -1;

fs::path view_picture_path(const fs::path& project) { return fs::path(project).concat(L".view.png"); }

fs::path newest_picture(const fs::path& of) {
    std::error_code ec;
    if (of.extension() == L".png") return fs::exists(of, ec) ? of : start_picture_path(echo::path_utf8(of.stem()));
    const fs::path view = view_picture_path(of);
    return fs::exists(view, ec) ? view : project_thumbnail_path(of);
}

// Fits the picture into a tile, centred, each tile pixel the mean of the source pixels it covers.
std::vector<std::uint8_t> fit_tile(const importers::mesh::RgbaImage& image, Tile& fitted) {
    std::vector<std::uint8_t> tile(std::size_t{kTileEdge} * kTileEdge * 4, 0);
    const u32 longest = std::max(image.width, image.height);
    const u32 w = std::max<u32>(1, static_cast<u32>(std::uint64_t{image.width} * kTileEdge / longest));
    const u32 h = std::max<u32>(1, static_cast<u32>(std::uint64_t{image.height} * kTileEdge / longest));
    const u32 left = (kTileEdge - w) / 2, top = (kTileEdge - h) / 2;
    fitted.width = static_cast<float>(w) / kTileEdge;
    fitted.height = static_cast<float>(h) / kTileEdge;
    for (u32 y = 0; y < h; ++y) {
        const u32 y0 = static_cast<u32>(std::uint64_t{y} * image.height / h);
        const u32 y1 = std::max(y0 + 1, static_cast<u32>(std::uint64_t{y + 1} * image.height / h));
        for (u32 x = 0; x < w; ++x) {
            const u32 x0 = static_cast<u32>(std::uint64_t{x} * image.width / w);
            const u32 x1 = std::max(x0 + 1, static_cast<u32>(std::uint64_t{x + 1} * image.width / w));
            std::array<std::uint64_t, 3> sum{};
            for (u32 sy = y0; sy < y1; ++sy) {
                const std::uint8_t* row = image.rgba.data() + (std::size_t{sy} * image.width + x0) * 4;
                for (u32 sx = x0; sx < x1; ++sx, row += 4) {
                    sum[0] += row[0];
                    sum[1] += row[1];
                    sum[2] += row[2];
                }
            }
            const std::uint64_t count = std::uint64_t{y1 - y0} * (x1 - x0);
            std::uint8_t* out = tile.data() + (std::size_t{top + y} * kTileEdge + left + x) * 4;
            for (int c = 0; c < 3; ++c) out[c] = static_cast<std::uint8_t>(sum[c] / count);
            out[3] = 255;
        }
    }
    return tile;
}

bool upload_picture(Tile& tile, const fs::path& png) {
    std::ifstream                   in(png, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    importers::mesh::RgbaImage      image;
    std::string                     error;
    if (bytes.empty() || !importers::mesh::decode_png(bytes, image, error) || image.width == 0 || image.height == 0) return false;
    return upload_thumbnail(kFirstTile + static_cast<u32>(&tile - g_tiles.data()), fit_tile(image, tile));
}

// One decode per frame, so a long list never stalls one.
void refresh(Tile& tile) {
    const double now = ImGui::GetTime();
    if (now - tile.checked_at < kCheckEvery || g_decoded_frame == ImGui::GetFrameCount()) return;
    tile.checked_at = now;
    const fs::path           png = newest_picture(tile.of);
    std::error_code          unreadable;
    const fs::file_time_type written = png.empty() ? fs::file_time_type{} : fs::last_write_time(png, unreadable);
    if (png.empty() || unreadable) {
        tile.width = 0.f;
        return;
    }
    if (tile.width > 0.f && tile.written == written) return;
    g_decoded_frame = ImGui::GetFrameCount();
    tile.written = written;
    if (!upload_picture(tile, png)) tile.width = 0.f;
}

Tile& tile_of(const fs::path& of) {
    auto found = std::ranges::find_if(g_tiles, [&](const Tile& t) { return t.of.native() == of.native(); });
    if (found == g_tiles.end()) {
        found = std::ranges::min_element(g_tiles, {}, &Tile::drawn_frame);
        *found = Tile{.of = of};
    }
    found->drawn_frame = ImGui::GetFrameCount();
    return *found;
}

ImU32 kind_colour(std::string_view icon) {
    if (icon == ICON_LC_GOAL) return tok::accent;
    if (icon == ICON_LC_CROSSHAIR) return tok::team_orange;
    if (icon == ICON_LC_USERS) return tok::ok;
    if (icon == ICON_LC_GRADUATION_CAP) return tok::warn;
    return tok::text_2;
}

// The kind's icon with rings around it, in the kind's colour.
void draw_no_picture(ImDrawList* draw, const char* icon, ImVec2 at, ImVec2 end) {
    const ImU32  colour = kind_colour(icon);
    const auto   faint = [&](u32 alpha) { return (colour & 0x00FFFFFFu) | (alpha << 24); };
    const ImVec2 middle((at.x + end.x) * 0.5f, (at.y + end.y) * 0.5f), room = ImGui::CalcTextSize(icon);
    draw->AddRectFilled(at, end, tok::bg_raised, px(4));
    draw->AddRectFilled(at, end, faint(0x14), px(4));
    draw->PushClipRect(at, end, true);
    for (int ring = 2; ring <= 5; ++ring) draw->AddCircle(middle, room.y * 0.85f * static_cast<float>(ring), faint(0x30u - 0x08u * static_cast<u32>(ring - 2)), 0, px(1));
    draw->AddCircleFilled(middle, room.y * 0.95f, faint(0x28));
    draw->PopClipRect();
    draw->AddText(ImVec2(middle.x - room.x * 0.5f, middle.y - room.y * 0.5f), faint(0xE0), icon);
}

void keep_picture(Shell& s, const fs::path& png) {
    const Status kept = capture_view_picture(s, png);
    for (const Diagnostic& d : kept.diagnostics()) log(s, LogLevel::Info, d.message);
}

}  // namespace

void draw_map_picture(ImDrawList* draw, const fs::path& of, const char* icon, ImVec2 at, ImVec2 size) {
    const ImVec2 end(at.x + size.x, at.y + size.y);
    Tile&        tile = tile_of(of);
    const ThumbnailAtlas atlas = thumbnail_atlas();   // made on first use, before the first upload
    refresh(tile);
    if (tile.width <= 0.f || atlas.columns == 0) {
        draw_no_picture(draw, icon, at, end);
        return;
    }
    // Fills the place: what doesn't fit its shape is cut off evenly on both sides.
    const float shape = size.x / size.y, own = tile.width / tile.height;
    const float w = own > shape ? tile.height * shape : tile.width;
    const float h = own > shape ? tile.height : tile.width / shape;
    const u32   index = kFirstTile + static_cast<u32>(&tile - g_tiles.data());
    const float step = 1.f / static_cast<float>(atlas.columns);
    const ImVec2 middle((static_cast<float>(index % atlas.columns) + 0.5f) * step, (static_cast<float>(index / atlas.columns) + 0.5f) * step);
    const ImVec2 half(w * step * 0.5f, h * step * 0.5f);
    draw->AddImageRounded(atlas.texture, at, end, ImVec2(middle.x - half.x, middle.y - half.y), ImVec2(middle.x + half.x, middle.y + half.y),
                          IM_COL32_WHITE, px(4));
}

void keep_map_picture(Shell& s) {
    if (const fs::path& project = s.session().project_path(); s.renderer && !project.empty()) keep_picture(s, view_picture_path(project));
}

void keep_level_picture(Shell& s) {
    if (!s.renderer || !s.session().is_open() || !s.session().project_path().empty() || has_unsaved_edits(s)) return;
    if (!s.session().map_name().empty()) return;   // a new map that isn't saved yet: it still carries the name of the level it came from
    const std::string& level = s.session().settings().level_name;
    if (level_kind(level).empty()) return;
    const fs::path  png = level_picture_path(level);
    std::error_code ec;
    fs::create_directories(png.parent_path(), ec);
    keep_picture(s, png);
}

fs::path level_picture_path(std::string_view level) {
    // level_pictures, the folder until 0.3.0, could hold pictures of the user's own maps.
    return echo::app_data_root() / L"level_views" / echo::path_from_utf8(std::string(level) + ".png");
}

fs::path start_picture_path(std::string_view key) {
    static const fs::path folder = ui::executable_dir() / L"data" / L"ui" / L"start_pictures";
    return folder / echo::path_from_utf8(std::string(key) + ".png");
}

}  // namespace echo::shell
