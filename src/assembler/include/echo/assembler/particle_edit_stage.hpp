#pragma once
// The particle effect edit stage (PARTICLES Â§3.7): every effect fork a placed emitter plays becomes the
// CGParticleEffectResourceWin10 pair under the fork's own key, lowered over its stock base.

#include <memory>

#include <echo_contracts.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_particle_edit_stage();

}  // namespace echo
