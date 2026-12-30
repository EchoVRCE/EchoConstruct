#pragma once
// PARTICLES §3.7 (A1): forks of the game's particle effects. A fork is a ParticleEffectEdit resource under a new
// map-scoped key; the emitters that play it name that key. The Effect card's buttons, the Effect panel and the agent's
// effect.fork / effect_recipe all go through these functions, so the GUI and the agent make the same bytes.
#include <echo_contracts.hpp>

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace echo::ui {

class EditorController;

struct EmitterRef {
    ActorId actor{};
    u32     component{};
    bool operator==(const EmitterRef&) const = default;
};

// The effect key a particle row plays; nullopt for a row that stores none.
std::optional<u64> played_effect(const model::ComponentInstance&);
// Every emitter in the Document playing `effect`, in actor order.
std::vector<EmitterRef> emitters_playing(const model::Document&, u64 effect);
// The fork resource named `key`; null when `key` is not a fork.
const model::Resource* effect_fork(const model::Document&, u64 key);
const model::ParticleEffectEditBody* effect_fork_body(const model::Document&, u64 key);

// Makes a fork of `from` (a stock effect, or a fork whose recipe it copies) and points `rows` at it, as ONE History
// step. Returns the fork's key. Refuses rows that are not particle emitters, and a stock effect the catalog does not
// list (E_FIELD_ENUM).
Result<u64> fork_effect(EditorController&, u64 from, std::span<const EmitterRef> rows);
// Replaces fork `key`'s recipe after lowering it once (the same function export runs), as ONE History step.
Status set_effect_recipe(EditorController&, u64 key, model::ParticleEffectEditBody next, std::string label);
// `next` with one swap or default applied; the refusals are the lowering's plus E_FIELD_ENUM for a texture that is
// neither a game texture nor one of the Document's.
Status set_fork_texture(EditorController&, u64 key, u32 row, u64 texture);
Status set_fork_graph(EditorController&, u64 key, u32 row, u64 graph);
Status set_fork_default(EditorController&, u64 key, const model::particle::EffectParam&);

// What the fork ships: lowered over its stock base read from the controller's corpus.
Result<std::pair<std::vector<u8>, std::vector<u8>>> lower_effect_fork(const EditorController&, const model::ParticleEffectEditBody&);
// "CODE: reason and next action" when texture swaps on `fork` are refused (FACTS j open: the base has a GPU half); empty
// when allowed. A nonzero `wanted` texture names game effects that already use it, the safe bases to fork instead.
std::string fork_texture_lock(const EditorController&, const model::ParticleEffectEditBody&, u64 wanted = 0);

// The card-to-panel seam: the card names the fork, the shell's Effect panel shows it.
void open_effect_editor(u64 fork);
u64  effect_editor_target();
void set_effect_editor_opener(std::function<void()>);

// Must-fail lever (agent_parity_tests): the fork is made but no emitter is pointed at it.
inline bool g_mutant_fx_fork_no_repoint = false;

}  // namespace echo::ui
