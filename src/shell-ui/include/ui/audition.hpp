#pragma once
// Sound preview (design 3.11 item 3). The player that decodes the game's banks on a worker and plays through XAudio2
// isn't part of the editor yet: it needs third-party files. Until a player is installed, every sound
// reports NotAvailable with the words the picker shows. UI thread only.
#include <echo/foundation/primitives.hpp>

#include <memory>
#include <string>
#include <string_view>

namespace echo::ui::audition {

enum class State : u8 { NotAvailable, Loading, Ready, Playing, Failed };

struct Status {
    State       state = State::NotAvailable;
    std::string reason;   // user words, for NotAvailable and Failed
};

// What item 3 installs. Every call returns at once: decoding and playback belong on the player's own worker.
class Player {
public:
    virtual ~Player() = default;
    virtual Status status(u32 event) const = 0;
    virtual void   play(u32 event) = 0;   // replaces whatever plays
    virtual void   stop() = 0;
};

void             install_player(std::unique_ptr<Player>);   // nullptr removes it, stopping what plays
bool             available() noexcept;
Status           status(u32 event);
void             play(u32 event);   // nothing without a player
void             stop();
std::string_view not_available_reason() noexcept;

}  // namespace echo::ui::audition
