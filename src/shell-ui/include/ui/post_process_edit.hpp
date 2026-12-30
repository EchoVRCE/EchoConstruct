#pragma once
// The level's post-process look (CGFSEffectsResource) as named exposure, tone-curve and bloom values. Every
// read and write goes through render::decode/encode_look_constants, so the bytes this module cannot name
// survive an edit untouched, and the edited bytes are what EmitPostProcess ships.
#include <span>
#include <string>
#include <string_view>

#include <echo/renderer/look_constants.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

enum class PostGroup : u8 { Exposure, ToneCurve, Bloom, Advanced };

struct PostField {
    std::string_view id;      // the agent's `post.set` field name
    std::string_view label;
    PostGroup        group;
    bool             whole;   // a u32 in the asset; values are rounded
    f32              min, max, step;
    std::string_view tip;
};

std::span<const PostField> post_fields() noexcept;
const PostField*           find_post_field(std::string_view id) noexcept;

enum class PostState : u8 { NoLevel, GameDefaults, Unreadable, Own };

struct PostLook {
    PostState                state{PostState::NoLevel};
    render::LookConstants    look;    // valid when state == Own
    std::string              error;   // why an Unreadable look could not be decoded
};

// Decoded once per document edit (EditorController::edit_revision), not per frame.
const PostLook& post_look(const EditorController&);
f32             post_value(const render::LookConstants&, const PostField&) noexcept;
std::string_view tone_curve_name(u32 tone_type) noexcept;

// One undo entry. Refused, with the reason, when no level is open, the level has no look, the field is
// unknown or the value is outside the field's range.
Status set_post_value(EditorController&, std::string_view field_id, f32 value);
// Gives a level that uses the game's defaults its own look, starting from those defaults, so the picture
// does not change until a value is edited. One undo entry; refused when the level already has one.
Status customize_post(EditorController&);

namespace detail {
enum class PostMutant : u8 { None, DropEdit };
inline PostMutant g_post_mutant = PostMutant::None;
}  // namespace detail

}  // namespace echo::ui
