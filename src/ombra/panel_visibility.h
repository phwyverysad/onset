// Whether on-screen panels may be up over a game now. One pure decision, so what keeps the drawing
// process alive, what add-ons are told and the tests all agree.
#pragma once

#include "ombra/window_target.h"

#include <cstdint>
#include <vector>

namespace ombra {

enum class PanelsShown : uint8_t {
    kShown,
    kOff,         // the user switched all panels off
    kNoGame,      // no game, or it has no window
    kFullscreen,  // it owns its display: no window of ours can be seen over it
    kBehind,      // its display shows something else
};
const char* PanelsShownName(PanelsShown s);  // "shown", "off", "no_game", "fullscreen", "behind"

// The game's window in `windows` (in z-order, as SnapshotTargetWindows gives them), or -1: the one in
// front, else its largest one that isn't minimized, else a minimized one.
int GameWindowOf(const std::vector<WindowCandidate>& windows, uint32_t game_pid);

// Whether the game is what its display shows. It needn't be in front: a click on another display, or a
// small window over it, leaves it so. A window over a good part of it doesn't, until the game is in
// front again.
bool GameIsShown(const std::vector<WindowCandidate>& windows, int game);

// `on`: the user's switch for all panels. `owns_display`: the game's window is in any kind of
// fullscreen that hides other windows (GameOwnsDisplay).
PanelsShown DecidePanels(bool on, const std::vector<WindowCandidate>& windows, int game, bool owns_display);

}  // namespace ombra
