#include <ui/audition.hpp>

#include <utility>

namespace echo::ui::audition {
namespace {

std::unique_ptr<Player> g_player;

constexpr std::string_view kNotAvailable = "No preview: this version of the editor cannot play the game's sounds yet.";

}  // namespace

void install_player(std::unique_ptr<Player> player) {
    if (g_player) g_player->stop();
    g_player = std::move(player);
}

bool available() noexcept { return g_player != nullptr; }

Status status(u32 event) {
    if (!g_player) return {State::NotAvailable, std::string(kNotAvailable)};
    return g_player->status(event);
}

void play(u32 event) {
    if (g_player) g_player->play(event);
}

void stop() {
    if (g_player) g_player->stop();
}

std::string_view not_available_reason() noexcept { return kNotAvailable; }

}  // namespace echo::ui::audition
