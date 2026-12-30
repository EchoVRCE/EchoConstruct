// FW-SCREENS3's origin recognisers (FWR-30 R3a, FWR-36) and its Resource-record remover (design 2.7 rule 3, K3).
// Module headers only: tests/fw_origin_main.cpp compiles this file into fw_origin_tests.
#include <algorithm>
#include <span>
#include <unordered_map>
#include <vector>

#include <echo/persistence/feature_origins.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/origin_rebuild.hpp>
#include <ui/screen_edits.hpp>

namespace echo::ui::origin_screens3 {
namespace {

// By kind, not by key (ORIGIN-MODEL-CORRECTION 3): the fw_screens3/<n> key may name the map's old name after
// Save As, so it is not what is matched.
constexpr std::string_view kOverMatch =
    "Pictures put on screens with EchoConstruct 0.2.1's \"Your own picture\", a material's texture that a screen also "
    "shows, and every texture of the map that nothing uses (no screen shows it and no material or object names it) read "
    "as own pictures. While a screen of the map cannot be read, every texture of the map does.";

constexpr std::string_view kShapesOverMatch =
    "Every object of the map that shows a screen reads as made from a new shape: the game's own screens, and copies "
    "of shapes from the checked set, included. A screen's shape is not kept on the object, and the donors are known "
    "only from the stock levels, which the rebuild does not read.";

model::FeatureOrigin picture_row(u64 texture, const std::unordered_map<u64, u32>& numbers, std::string_view gate) {
    model::FeatureOrigin row;
    row.subject = model::FeatureOrigin::Subject::Resource;
    row.key     = texture;
    if (const auto held = numbers.find(texture); held != numbers.end()) row.index = held->second;
    row.gate    = std::string(gate);
    row.carry   = evidence::carries(gate);
    return row;
}

std::vector<model::FeatureOrigin> recognise_own_pictures(const OriginRecognizeContext& ctx) {
    std::vector<model::FeatureOrigin> rows;
    const screen_edits::OwnPictures held    = screen_edits::own_pictures(ctx.doc);
    std::unordered_map<u64, u32>    numbers = screen_edits::picture_numbers(ctx.doc);
    if (held.unread != 0) {
        // A screen that cannot be read may show any of them: never under-match.
        for (const model::Resource& r : ctx.doc.resources)
            if (r.kind == model::ResourceKind::Texture) rows.push_back(picture_row(static_cast<u64>(r.name), numbers, ctx.gate));
    } else {
        // FWR-79: a picture numbered on the fly is recorded under the number its label shows.
        for (const screen_edits::OwnPicture& p : held.pictures)
            if (p.number != 0) numbers[p.texture] = p.number;
        rows.reserve(held.pictures.size() + held.unclaimed.size() + 1);
        for (const screen_edits::OwnPicture& p : held.pictures) rows.push_back(picture_row(p.texture, numbers, ctx.gate));
        // The record may be what was damaged, so a texture nothing claims may be an own picture that no screen shows.
        if (screen_edits::mutant_for_test() != screen_edits::Mutant::UnclaimedUnmatched)
            for (const u64 texture : held.unclaimed) rows.push_back(picture_row(texture, numbers, ctx.gate));
    }
    // The mark keeps every number given so far, a removed picture's included, from being given again.
    u32 mark = 0;
    for (const auto& [key, number] : numbers) mark = std::max(mark, number);
    if (mark != 0) {
        numbers[screen_edits::kPictureNumberMark] = mark;
        rows.push_back(picture_row(screen_edits::kPictureNumberMark, numbers, ctx.gate));
    }
    return rows;
}

// By kind: every screen object. Never under-matches a screen New screen made from a new shape.
std::vector<model::FeatureOrigin> recognise_more_shapes(const OriginRecognizeContext& ctx) {
    std::vector<model::FeatureOrigin> rows;
    for (const model::Actor& a : ctx.doc.actors) {
        if (gamemode::screen_canvas_rows(ctx.doc, a).empty()) continue;
        model::FeatureOrigin row;
        row.subject = model::FeatureOrigin::Subject::Actor;
        row.key     = static_cast<u64>(a.nodeid);
        row.gate    = std::string(ctx.gate);
        row.carry   = evidence::carries(ctx.gate);
        rows.push_back(std::move(row));
    }
    return rows;
}

Result<persist::AuthoredCommand> remove_own_picture(const model::Document& doc, u64 texture) {
    return screen_edits::picture_removal(doc, std::span(&texture, 1), "Remove picture");
}

const OriginRecognizerRegistration         kOwnPicturesRecogniser{feature_keys::kScreensOwnPictures, recognise_own_pictures, kOverMatch};
const OriginRecognizerRegistration         kMoreShapesRecogniser{feature_keys::kScreensMoreShapes, recognise_more_shapes, kShapesOverMatch};
const persist::ResourceRemoverRegistration kOwnPicturesRemover{feature_keys::kScreensOwnPictures, remove_own_picture};

}  // namespace
}  // namespace echo::ui::origin_screens3
